# Dinero shielded protocol fork

This is a working Option B prototype. New keys, note commitments, nullifiers, tree roots, encrypted notes, transaction commitments, signatures and proving parameters use Dinero domains. A holder can spend a historical Orchard note into the new pool and spend the resulting note under the new rules. The migration amount is private. The fee is public.

Core's production dispatch still selects profile 1. The candidate has a standalone Rust block evaluator and wallet C ABI. The regression network supplies an explicit activation height. Mainnet and testnet have no activation configured.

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

The public transaction contains neither leg's amount, amount-bearing effect hash or individual binding signature. Publishing an individual binding signature would let an observer test guesses for that leg's amount. The state exposes a combined shielded reserve, which decreases only by the public fee for these two transaction kinds. Observers can see that a migration occurred, its fee, action counts and timing. A recipient's viewing key can recover its own notes locally. Wallet construction requests containing private amounts stay inside the wallet process.

Migration is owner-authorized. An old seed or spending key and a historical witness are required. A restored wallet derives a distinct new receiver from the same seed. The candidate gives historical notes no expiry. A watch-only wallet can scan and needs its signer to move funds. A node cannot rewrite an owner's note on activation.

## Wire contract

Integers are little endian. The header is a four-byte numeric version 7, two zero marker bytes, eight ASCII bytes `DNORCHTX`, profile byte 3, and a four-byte payload length. The payload starts with a one-byte kind and an eight-byte fee. A blob has a four-byte length prefix. The frame limit is 100,000 bytes, the bundle limit is 65,536 bytes, and the decoder requires exact consumption.

| Kind | Remaining payload |
| --- | --- |
| 1, migration | Exit blob, credit blob, 64-byte joint binding signature |
| 2, private payment | One native `DNORCH02` profile-2 bundle. Its net public value equals the fee |

A migration blob contains its eight-byte role tag (`DNMEXIT1` or `DNMCRED1`), a u32 action count, a 32-byte anchor, the signed actions, and a Halo 2 proof. The role fixes the flags. The credit anchor must be the new empty root. Each action contains five 32-byte fields (value commitment, nullifier, randomized key, note commitment, ephemeral key), 580 and 80 bytes of ciphertext and a 64-byte spend signature. The proof length is exactly `2720 + 2272 × action_count`. The public reference migration is 18,252 bytes.

Each leg effect hashes its domain, role, anchor, count and the ordered action fields through their ciphertexts. The common digest binds the signing domain, network byte, genesis in wire order, upgrade identifier, frame prefix through the profile, kind, fee and both ordered effects. A payment binds its native bundle effect in the same context. The transaction ID is double SHA-256 of the entire canonical frame in raw wire order. The independent Python decoder reconstructs the migration digest and transaction ID from the public bytes. [Wire vector checker](tests/check_wire.py)

## State and clients

The activation parent supplies authenticated historical roots, spent nullifiers and shielded supply. The old tree freezes for exit witnesses. Exit nullifiers enter the historical spent set. New commitments, including padding, enter a new frontier in action order. Spend anchors must belong to the active parent. Block connection stages all changes until the entire block verifies. Disconnect restores the tip, root, nullifier sets and aggregate supply together. [Reference block evaluator](src/state.rs)

The shared wallet ABI derives viewing keys and receivers, constructs migrations and payments from authenticated witnesses, verifies frames, and scans received notes. The same C client exercised these paths on macOS arm64, an iOS 18.5 arm64 simulator and an Android API 35 arm64 emulator. The tests use synthetic credentials. The shipped Qt, Swift and Android apps still use their existing wallet flows. [Wallet ABI](include/dinero_shielded_v2.h) · [Portable client test](tests/client.c)

## Reproduce

From this directory, use Python 3.12 or newer and the repository-pinned Rust 1.91.1 toolchain. Supply the original archive from the pinned Orchard rehearsal. Its SHA-256 is `99724230d5e1d43fe1a5df14f2a5a0258b441daa5a78a33c2e7d2f186e7d7167`. Preparation verifies the archive and derives private path packages under the ignored build directory. Cargo runs frozen from the offline source. [Archived input in DineroLabs/orchard](https://github.com/DineroLabs/orchard/blob/592c2d60f8a4ddf234ec314af52616999917d3c3/dinero-qualification/dinero-rust-sources.tar.gz)

```sh
python3 prepare.py /path/to/dinero-rust-sources.tar.gz --test
bash tests/build_client.sh macos
build/client-macos tests/vectors/migration.bin tests/vectors/payment.bin \
  tests/vectors/hd-funding.bin tests/vectors/hd-funding.witness tests/vectors/migration.witness
```

The client builder also accepts `ios-sim` and `android`. Set `ANDROID_NDK_HOME` for Android. Run the resulting client and the same five vector files on the target. All amounts in these fixtures are base units. The private fixtures use the regtest genesis and the experimental upgrade identifier `DN02` in wire order.

## Remaining hard-fork integration

1. Integrate height-based dispatch in Core's typed transaction reader, mempool, block connection and mining. Historical replay must select profile 1 below activation. From activation, ordinary legacy transactions that can create new spendable legacy notes must be excluded. This prototype covers shielded migration and private payments. Transparent deposits and withdrawals need their own authenticated envelope and fee rules.
2. Extend the authenticated state root, database, snapshot import/export, undo and cold reindex paths for the frozen historical roots, both spent sets, new frontier and combined reserve. Compare two nodes through a fork-boundary reorg and restart.
3. Wire the shared ABI into Qt and both NodeCore mobile clients. Version receiver and viewing-key imports, compact scanning, encrypted note storage, witness recovery and interrupted migration retries. Qualify old-seed restore, watch-only and offline holders in the actual applications.
4. Independently audit the two circuits and joint binding rule, freeze the vectors and identifiers, and coordinate signed desktop and mobile releases before selecting a production activation height.
