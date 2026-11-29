# Dinero: A Post-Quantum, Utreexo-Native Monetary System

**Revision 1.0 — November 2026**

**Armin Hajdarevic**
**arminhaj@stanford.edu**

> **Revision history.** This is Revision 1.0, which describes the protocol as deployed on Dinero mainnet (genesis 17 April 2026, Orchard shielded pool active since block 150000 on 10 November 2026). Revision 0.1 ("A Two-Lane Monetary System", March 2026) described a CLSAG-based private lane that was not deployed. The private lane that actually shipped is derived from the Zcash Orchard protocol. Where Rev 0.1 and the deployed protocol differ, this revision follows the deployed protocol.

---

## Abstract

Dinero is an open-source, MIT-licensed proof-of-work cryptocurrency that combines three design commitments within a single chain: (1) a post-quantum signature scheme — NIST FIPS 204 ML-DSA-65 — accepted at the consensus layer from block 0, (2) Utreexo as a mandatory cryptographic accumulator for the UTXO set, committed inside every block header, and (3) a shielded transaction pool derived from the Zcash Orchard protocol, activated at block 150000. Transparent spends use Taproot (BIP341); post-quantum spends use a Pay-to-Merkle-Root (P2MR) witness-v3 output type; shielded spends use Orchard circuits verified under the Halo 2 proof system. Blocks are produced on a two-minute target spacing (one minute after the block-150000 activation). The chain launched without a premine, without an ICO, and with a 100 DIN OP_RETURN burn at genesis. This paper describes what has been built, with activation heights taken from the live chainparams and dependencies taken from the live dependency manifests. Where Dinero depends on prior work, that work is credited in the acknowledgments.

---

## 1. What Dinero Is

Dinero's design is organized around three commitments that the protocol enforces, rather than proposes:

1. **Validation should remain accessible.** A full node should not require a multi-gigabyte UTXO database on disk. The chain therefore uses Utreexo — Dryja's hash-based dynamic accumulator — as the consensus-level representation of the UTXO set. The accumulator root is committed in the block header and covered by proof of work. Mobile wallets validate against the same primitive the miner committed to, through an embedded C++ library.

2. **Post-quantum signatures should be available at the consensus layer before they are needed, not after.** The chain accepts ML-DSA-65 (FIPS 204) spends from block 0 via a witness-v3 Pay-to-Merkle-Root output type. The signature-scheme registry reserves slots for FALCON-512 and SPHINCS+-128s so that adding or retiring a scheme is a registry change rather than a redesign.

3. **A credibly private lane should be available on the same chain and under the same monetary policy as the transparent lane.** The private lane uses the Zcash Orchard protocol — Halo 2 proofs, pasta curves, note-commitment and nullifier trees — rather than a design we invented. The protocol was activated on 10 November 2026 at block height 150000.

What Dinero does not try to do: define new cryptography, replace Bitcoin, host general-purpose smart contracts, or extend its scope beyond money. Where Dinero uses established designs, it uses them directly, acknowledges them, and takes operational responsibility for running them correctly on a live chain.

---

## 2. Feature Status

The following table lists each major protocol feature, its mainnet activation height from `src/consensus/chainparams_impl.cpp`, and its status. "Live" means enforced by consensus on mainnet at the given height. "Opt-in" means available but not required. "Reserved" means specified in the codebase but with `activation_height = UINT32_MAX` (not activated).

| Feature | Mainnet height | Status |
|---|---|---|
| Utreexo accumulator in header | 0 (genesis) | Live, mandatory |
| Taproot (BIP341) key-path and script-path | 1 | Live |
| Coinbase-structure rules | 1 | Live |
| Confidential output format (serialization) | 1 | Live (field present) |
| P2MR output type / ML-DSA-65 spends | 0 | Live, opt-in |
| CTV (`OP_CHECKTEMPLATEVERIFY`, BIP-119) | 100000 | Live |
| CCV (`OP_CHECKCONTRACTVERIFY`, BIP-443/MATT) | 100000 | Live |
| CSFS (`OP_CHECKSIGFROMSTACK`, BIP-348) | — | Reserved, not activated |
| `OP_TXHASH` (BIP-346) | — | Reserved, not activated |
| Shielded pool — initial activation | 8650 | Live |
| Shielded pool — input binding | 32300 | Live |
| Shielded pool — commitment-value binding | 61000 | Live |
| Shielded pool — spend auth | 110000 | Live |
| State commitment / contextual locks | 111000 | Live |
| Orchard shielded pool + catalog commitment | 150000 | Live (10 November 2026) |
| 60-second block target | 150000 | Live |

The remainder of this document describes the live features in more depth. Reserved features are noted where relevant but are not part of the current consensus rules.

---

## 3. Block and Header

Every Dinero block carries a fixed 128-byte header. The layout is specified in `docs/BLOCK_HEADER_V1.md` and enforced at compile time:

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | `version` |
| 4 | 32 | `prev_block_hash` |
| 36 | 32 | `merkle_root` (transactions) |
| 68 | 32 | `utreexo_root` |
| 100 | 8 | `timestamp` (64-bit Unix seconds) |
| 108 | 4 | `difficulty` (compact "nBits" encoding) |
| 112 | 4 | `nonce` |
| 116 | 12 | `reserved` (must be zero) |

The block hash is `SHA-256d(header[0..128])`. The accumulator root is therefore covered by proof of work: a miner cannot find a valid nonce for a header with an incorrect `utreexo_root` without producing a SHA-256 collision.

The 12 reserved bytes are required to be zero in the current version; non-zero reserved bytes invalidate the block. The 64-bit timestamp removes the year-2106 overflow present in Bitcoin's 32-bit field.

Genesis is specified in `include/consensus/subsidy.h` with `GENESIS_TIME = 1776384000`, which corresponds to **2026-04-17 00:00:00 UTC**. The genesis block hash on mainnet is `0000001c36abf27e2c233ff40ed0c08888926c24450f3bff82a047ae1528b76f`.

---

## 4. Transparent Spends

Dinero supports two transparent spend models from the earliest heights, selected by witness version.

### 4.1 Taproot (BIP341, BIP342)

Taproot is active at `taproot_scriptpath_activation_height = 1`. Key-path spends are a single Schnorr signature (BIP340) over a `secp256k1` x-only public key. Script-path spends evaluate a Tapscript leaf against a Merkle-committed script tree. The behaviour matches Bitcoin BIP341/BIP342 at the level of the witness-verification algorithm.

Transparent addresses use Bech32m (BIP350) encoding with the `din1` human-readable part on mainnet.

### 4.2 Covenants

Two Tapscript covenant opcodes are active at `MAINNET_COVENANT_PROFILE_V1_HEIGHT = 100000`:

- **`OP_CHECKTEMPLATEVERIFY`** (CTV, BIP-119) — commits an output to be spendable only by a transaction matching a pre-committed template hash.
- **`OP_CHECKCONTRACTVERIFY`** (CCV, BIP-443, MATT) — enables state-carrying UTXOs by verifying that an output's `scriptPubKey` is derived from a specified public key tweaked with committed data.

Two further covenant opcodes are **specified but not activated**: `OP_CHECKSIGFROMSTACK` (CSFS, BIP-348) and `OP_TXHASH` (BIP-346). Their activation heights are `UINT32_MAX` in mainnet chainparams. Rev 0.1 of this paper stated that all four were active; that was premature.

The covenant model is intentionally narrower than a general-purpose virtual machine. Covenants constrain how value may move — vaults, treasury controls, payroll batching, escrow — not arbitrary application logic.

---

## 5. Post-Quantum Spends

Dinero accepts ML-DSA-65 spends from block 0 through a Pay-to-Merkle-Root (P2MR) output type, specified in `docs/consensus/V7_GENESIS_SPEC.md` and `include/consensus/pq/p2mr_consensus.h`. P2MR spending is **opt-in**: a wallet may produce Taproot outputs, P2MR outputs, or both. The default wallet behaviour and current usage mix are matters of policy, not consensus.

### 5.1 P2MR output format

A P2MR scriptPubKey is exactly 34 bytes: `0x53 0x20 <32-byte Merkle root>`. The leading `OP_3` (`0x53`) marks the output as witness version 3. The Merkle root commits to one or more post-quantum public keys under a tree of depth 0–8. At depth 0 (the common case) the root is `SHA-256(scheme_id || pubkey)`.

### 5.2 P2MR spend witness

A P2MR spend witness is a canonical structured payload (`scheme_id`, pubkey, signature, Merkle siblings, leaf index). Consensus validates, in order:

1. `scheme_id` is `ACCEPT` in the signature-scheme registry at the current height.
2. The signature verifies under the registry's scheme-specific verifier, over a BIP341-style sighash, using the revealed `pubkey_bytes`.
3. The recomputed Merkle root from the revealed leaf and siblings equals the 32-byte commitment in the output's `scriptPubKey`.

The five validation steps are implemented as separate pure functions and unit-tested in isolation.

### 5.3 Signature-scheme registry

The witness carries `scheme_id` explicitly. At mainnet genesis the registry contains one scheme:

- `scheme_id = 0x01` — **ML-DSA-65** (NIST FIPS 204; formerly CRYSTALS-Dilithium at security level 3).

Registry slots for **FALCON-512** and **SPHINCS+-128s** are reserved. Adding a scheme later does not change the witness wire format, does not require sender-wallet upgrades for existing recipients, and does not rewrite the consensus validation loop — it is a registry entry and a verifier wrapper.

ML-DSA-65 is used because it is a NIST-standardized scheme and because no quantum attack against the SHA-256 / `secp256k1` lineage is known today. The intent is to have the consensus rules in place before they are needed, not to retrofit them after an incident.

---

## 6. Utreexo

Dinero's UTXO set is represented by Utreexo — a dynamic hash-based accumulator proposed by Thaddeus Dryja and collaborators at the MIT Digital Currency Initiative. The accumulator is a forest of perfect binary Merkle trees; its state is the ordered set of tree roots, typically a handful of 32-byte hashes regardless of how many UTXOs exist.

In Dinero, Utreexo is consensus-mandatory from block 0: every block header carries the after-state accumulator commitment at offset 68, and every node verifies it. Two implementations are maintained — a full `UtreexoForest` used by bridge nodes, and a roots-only `UtreexoStump` used by compact state nodes that store ~2 KB rather than the full forest.

The engineering of Utreexo as a consensus-critical component — header commitment layout, two-pass block validation, state-transition proofs for fully stateless verification, crash and reorg recovery, and the specific bugs encountered during live deployment — is described in a companion paper, *Utreexo in Production* (`UTREEXO-WHITEPAPER.md`).

---

## 7. Shielded Pool (Orchard)

The private lane activated at block height 150000 on 10 November 2026 is derived from the Zcash Orchard protocol. The implementation uses the upstream `orchard` Rust crate (version 0.16.0 in Dinero's `rust/orchard_backend/Cargo.lock`), together with `halo2_proofs` 0.4.0, `halo2_gadgets` 0.6.0, `pasta_curves` 0.6.1, and `incrementalmerkletree` 0.9.0. The protocol is post-NU6.2 Orchard; the circuit is unmodified relative to upstream.

### 7.1 What Orchard provides

Orchard provides a note-and-nullifier shielded transaction model with zero-knowledge proofs:

- **Note commitments** hide output values and recipients. A note is an independent commitment to a value, recipient, and randomness, posted to the note-commitment tree.
- **Nullifiers** prevent double-spends. A spend reveals the nullifier of the note being consumed but does not reveal which commitment the nullifier came from.
- **Halo 2 proofs** on the Pallas curve (pasta curves family) prove that a spend is well-formed — the spent note is in the commitment tree, the nullifier is correctly derived, value is balanced, and the authorization signature is valid — without revealing any of those facts.

Unlike ring-signature designs, Orchard's anonymity set is the entire shielded pool: a spend proof is zero-knowledge with respect to *every* prior shielded note, not a small decoy ring.

### 7.2 Why Orchard rather than CLSAG

Rev 0.1 of this paper described a CLSAG-based private lane using Monero-style ring signatures, stealth addresses, and Pedersen commitments on `secp256k1`. That design was not deployed. The reasons for choosing Orchard instead are straightforward:

- **Larger anonymity set.** Orchard's anonymity set is the full shielded pool; a 16-member ring is a 16-member anonymity set.
- **Established production.** The Orchard protocol has been running on Zcash mainnet since the NU5 activation in May 2022; using it directly inherits that review surface and operational experience.
- **No custom cryptography.** Dinero does not define new cryptography. Depending on an unmodified upstream crate is a smaller and more auditable surface than a bespoke CLSAG-on-`secp256k1` adaptation.

### 7.3 Progressive earlier rollout

The shielded pool was not introduced as a single activation. A sequence of earlier heights introduced the component rules in order:

- `shielded_activation_height = 8650` — initial shielded output format.
- `shielded_input_binding_activation_height = 32300` — input binding.
- `shielded_cv_binding_activation_height = 61000` — commitment-value binding.
- `shielded_spend_auth_activation_height = 110000` — spend-auth signatures.
- `state_commitment_activation_height = 111000` — state commitment.
- `shielded_compact_activation_height = 150000` — compact adapter; coincident with Orchard activation.

Each rule is gated by a dedicated activation height in `include/consensus/chainparams.h` so that nodes evaluate `IsFeatureActive(height, activation_height)` rather than scattering `if (height >= constant)` branches through consensus code.

### 7.4 Activation operational experience

The cryptographic core of the 10 November 2026 activation worked as designed. The operator-facing machinery around it did not: an embedded miner shipped speaking legacy `getblocktemplate`, a shared diagnostic string overloaded three distinct storage conditions, and a backup system on one node held hardlinks to live database files. Recovery took about 18 hours end-to-end across four servers. No invalid block was ever accepted, no funds moved on an unverified proof, and no state rolled back. The detailed operations writeup — `docs/engineering/utreexo-and-orchard-in-production.md` and `docs/operations/activation-150000-mining-recovery.md` in the main repository — is the accurate reference for anyone considering similar activations.

---

## 8. Block Timing and Difficulty

The target block spacing was 120 seconds (2 minutes) from genesis through block 149999, and 60 seconds (1 minute) from block 150000 onward. The transition is gated by `sixty_second_activation_height = MAINNET_V8113_HEIGHT = 150000`.

Difficulty is retargeted every 720 blocks using the ASERT (Absolutely Scheduled Exponentially-weighted Rising Target) algorithm. ASERT was developed in the Bitcoin Cash ecosystem by Jonathan Toomim and Mark Lundeberg; its correctness properties relative to naïve interval-averaging algorithms are well studied.

---

## 9. Monetary Policy

The complete monetary policy is specified in `include/consensus/subsidy.h`, header-comment and code aligned to the same constants:

- **Genesis (height 0)**: 100 DIN burned via an unspendable `OP_RETURN` output. No spendable subsidy at height 0.
- **Proof-of-work emission (height 1+)**: initial subsidy 100 DIN per block, halving every 1,314,000 blocks.
- **Tail emission**: `max(halving_subsidy, floor)` per block. The floor is 1 DIN on the legacy (pre-60-second) schedule and 0.5 DIN at heights `>= sixty_second_activation_height`. The floor begins to bind at approximately epoch 7, which is ~35 years post-genesis at the legacy 2-minute spacing.
- **No premine.** `include/consensus/subsidy.h` is explicit: *"No premine. No hard cap."* The 100 DIN at genesis is the OP_RETURN burn; no address receives a spendable premined balance.
- **No ICO, no pre-allocation.** All spendable supply originated through proof-of-work mining from block 1 forward.
- **Denomination.** 1 DIN = 100,000,000 una (`UNA_PER_DIN`). The smallest unit is the *una*, following Bitcoin's satoshi convention.

Supply trajectory at the legacy 2-minute spacing: approximately 260.75M DIN through the first seven epochs (through height 9,198,000, ~35 years), with the 1 DIN/block tail then adding ~1.315M DIN per 5-year epoch. The supply is disinflationary — inflation approaches zero asymptotically — rather than hard-capped. The year-100 inflation rate is ~0.095%/year at the 1 DIN tail floor.

---

## 10. Node Architecture and Mobile Validation

The reference implementation, `dinero-v8`, is MIT-licensed C++ and comprises a full node, a Qt desktop wallet (with an embedded solo miner and Stratum V2 client), command-line tools, a Stratum V2 pool and mining stack, and a shared consensus library called **NodeCore** that runs inside native mobile wallets. The same Utreexo validation code runs on desktop and phone; a mobile wallet validates for itself against the accumulator root committed in the header rather than trusting a server.

**AssumeUTXO fast sync** is supported: a content-hash-pinned snapshot anchors a new node near the current tip. Because validity is already committed by the header's Utreexo root at the snapshot height, an AssumeUTXO node is making a strictly weaker assumption than a node assuming checkpoint hashes of the same chain.

---

## 11. Security Model

Dinero inherits the security assumptions of a proof-of-work UTXO chain: honest nodes converge on the valid chain under the consensus rules; adversaries cannot cheaply rewrite deep history without controlling substantial mining power; each full node independently validates every block. The post-quantum and shielded components extend this model with the following additional assumptions:

1. **Pre-image resistance of SHA-256** underpins both the Utreexo commitment and the Merkle commitment in `scriptPubKey` for P2MR outputs. A collision in SHA-256 would undermine both.
2. **ML-DSA-65 unforgeability** (NIST FIPS 204): an adversary cannot produce valid signatures without the corresponding private key. The scheme is specified against classical and quantum adversaries.
3. **Soundness of Halo 2 proofs on the Pallas curve**: a well-formed proof implies the proved statement. This includes the standard discrete-logarithm assumption on Pallas and the hardness properties of the Poseidon hash used within the circuits.
4. **Note-commitment and nullifier-tree correctness** as specified by the Orchard protocol: a note is in the tree if and only if it was validly committed, and a nullifier binds exactly one note.
5. **Soundness of the Taproot / BIP341 verification logic** on `secp256k1`.
6. **Network-layer assumptions.** Privacy properties of Orchard spends are cryptographic, not network-level. Timing, IP, and transaction-origination metadata may still leak information outside the proof envelope.
7. **Operational correctness at activation boundaries.** The 10 November 2026 Orchard activation exposed that cryptographic correctness is necessary but not sufficient; operator-facing tooling must also be correct at the activation boundary.

---

## 12. What Dinero Is Not

- Not a general-purpose smart-contract platform. Covenants constrain how value may move; there is no persistent contract state beyond CCV.
- Not a competitor to Bitcoin's monetary role. Dinero is a small chain with a specific research orientation (post-quantum signatures, Utreexo in consensus) that Bitcoin would have difficulty retrofitting.
- Not a novel-cryptography project. Where Dinero uses cryptography, it uses established schemes from established libraries. Any new cryptographic claim would have no business shipping here.
- Not a privacy guarantee against every adversary. Orchard provides strong on-chain privacy within its defined threat model; off-chain metadata (exchange disclosures, network observation, user behaviour) remain outside the envelope.

---

## 13. Reproducibility

The claims in this paper are verifiable from the public repository:

- **Genesis.** `dinero-cli getblockheader <genesis-hash>` returns `time = 1776384000`. The genesis hash on mainnet is `0000001c36abf27e2c233ff40ed0c08888926c24450f3bff82a047ae1528b76f`.
- **Header layout.** `docs/BLOCK_HEADER_V1.md` specifies the 128-byte layout; `include/consensus/block_header.h` enforces it at compile time.
- **Activation heights.** `src/consensus/chainparams_impl.cpp` (mainnet section) is the authoritative source; the status table in §2 of this paper is a direct read of that file.
- **Monetary policy.** `include/consensus/subsidy.h` defines every constant.
- **Orchard circuit versions.** `rust/orchard_backend/Cargo.lock` pins the exact crate versions; builds run with `--locked`.
- **ML-DSA reference vectors.** `include/consensus/pq/test_vectors/ml_dsa_65_sig_canary.h` contains a canary vector that must verify.

---

## 14. Status and Scope

Dinero is a small project with a small operator fleet and a modest install base. The point of this paper is not to assert that Dinero has solved anything. It is to describe the specific combination of established components that Dinero has placed under one consensus — Utreexo in the header, post-quantum signatures at the consensus layer, and the Orchard shielded protocol — and to be honest about what is live, what is draft, what has been activated, and what it took to activate it.

Where parameters are adjustable through project governance (covenant activation, additional PQ schemes, tail parameters), they are called out in this paper. Where parameters are frozen in code (header layout, genesis, initial subsidy, halving interval), they are called out as such.

---

## Acknowledgments

Dinero does not exist in a vacuum. Every major component of this protocol traces back to prior work. The acknowledgments here are not a formality: it is the author's position that honest acknowledgment of upstream contribution is a condition of using the work, not a courtesy.

**Bitcoin, UTXO, proof of work.** The UTXO transaction model, proof-of-work consensus, SHA-256d block hashing, and the overall shape of a decentralized electronic cash system originate with Satoshi Nakamoto, *"Bitcoin: A Peer-to-Peer Electronic Cash System"* (2008). The Bitcoin Core project, and the cryptographers and engineers who have developed and maintained it, are the lineage from which many of the specific designs used by Dinero descend.

**Taproot, Schnorr, Tapscript.** Taproot (BIP341) and Tapscript (BIP342) were designed by Pieter Wuille, Jonas Nick, and Anthony Towns. Schnorr signatures on `secp256k1` (BIP340) were specified by Pieter Wuille, Jonas Nick, and Tim Ruffing. Dinero's transparent spends use these constructions directly.

**libsecp256k1.** All `secp256k1` operations in Dinero use the libsecp256k1 library, primarily authored by Pieter Wuille with substantial contributions from Gregory Maxwell, Andrew Poelstra, and others in the Bitcoin Core project. libsecp256k1 is one of the best-audited cryptographic libraries in cryptocurrency and was adopted here without modification.

**Bech32 and Bech32m.** Transparent address encoding (`din1`) uses Bech32 (BIP173) by Pieter Wuille and Greg Maxwell, and Bech32m (BIP350) by Pieter Wuille.

**BIP32, BIP39.** Hierarchical deterministic wallet derivation follows BIP32, authored by Pieter Wuille. Mnemonic seed phrases use the BIP39 word list standard by Marek Palatinus, Pavol Rusnak, Aaron Voisine, and Sean Bowe.

**Utreexo.** The Utreexo accumulator used in Dinero's block header was proposed by Thaddeus Dryja in *"Utreexo: A dynamic hash-based accumulator optimized for the Bitcoin UTXO set"* (MIT Digital Currency Initiative, 2019). Dinero's deployment of Utreexo as a consensus-critical component — not as a sidecar — builds on Dryja's work and on the broader research around hash-based accumulators including Benaloh and de Mare, *"One-Way Accumulators"* (EUROCRYPT 1993), and the long line of Merkle-tree research since Merkle's original work.

**Zcash and the Orchard protocol.** The shielded pool activated at block 150000 uses the Orchard protocol as specified by the Zcash project and the Electric Coin Company. Orchard's design, circuit, and reference Rust implementation are the work of (among others) Daira Hopwood, Sean Bowe, Jack Grigg (`str4d`), Kris Nuttycombe, and the broader Zcash engineering group. The relevant specifications are the Orchard protocol specification, ZIP 224 (Orchard), and ZIP 316 (Unified Addresses).

**Halo 2 and the Pasta curves.** Dinero's shielded proofs are verified under Halo 2, developed at Electric Coin Company with substantial design work by Sean Bowe, Jack Grigg, and Daira Hopwood, building on *"Halo: Recursive Proof Composition without a Trusted Setup"* (Bowe, Grigg, Hopwood, 2019). Halo 2 operates on the Pasta curves (Pallas and Vesta), designed by Daira Hopwood. These are used in Dinero through the upstream `halo2_proofs`, `halo2_gadgets`, `orchard`, `pasta_curves`, and `incrementalmerkletree` crates with no modifications to the circuit.

**Post-quantum signatures.** ML-DSA (FIPS 204) is the NIST-standardized name for CRYSTALS-Dilithium, designed by Léo Ducas, Eike Kiltz, Tancrède Lepoint, Vadim Lyubashevsky, Peter Schwabe, Gregor Seiler, and Damien Stehlé. Dinero's P2MR output type uses ML-DSA-65 at security level 3. The scheme-registry design that reserves slots for FALCON-512 (Prest, Fouque, Hoffstein, Kirchner, Lyubashevsky, Pornin, Ricosset, Seiler, Whyte, Zhang) and SPHINCS+-128s (Bernstein, Hopwood, Hülsing, Lange, Niederhagen, Papachristodoulou, Schneider, Schwabe, Wilcox-O'Hearn) is a direct consequence of the NIST Post-Quantum Cryptography Standardization Project's work.

**PQClean.** The reference C implementations of ML-DSA used in Dinero draw from the PQClean project (Peter Schwabe, Matthias J. Kannwischer, and contributors), which provides clean, portable, deterministic implementations of NIST PQC candidates.

**Pedersen commitments and confidential transactions.** The Pedersen commitment scheme (Torben Pedersen, 1991) and its application to confidential blockchain transactions (Gregory Maxwell's *"Confidential Transactions"*, 2015) are part of the intellectual lineage of the broader confidential-transaction family. In Dinero, this appears indirectly through the `bulletproofs_ffi` vendored component and through the historical confidential-output scaffolding that preceded Orchard activation.

**Bulletproofs.** Dinero's vendored `bulletproofs_ffi` implements the Bulletproof range-proof system from Bünz, Bootle, Boneh, Poelstra, Wuille, and Maxwell, *"Bulletproofs: Short Proofs for Confidential Transactions and More"* (IEEE S&P, 2018). Where Dinero needs a range-proof primitive outside the Orchard circuit, Bulletproofs is the chosen construction.

**Covenants.** `OP_CHECKTEMPLATEVERIFY` (BIP-119) was designed by Jeremy Rubin. `OP_CHECKCONTRACTVERIFY` (BIP-443, MATT) was designed by Salvatore Ingala. `OP_CHECKSIGFROMSTACK` (BIP-348, reserved in Dinero) was formalized by Brandon Black and Jeremy Rubin. `OP_TXHASH` (BIP-346, reserved in Dinero) was designed by Steven Roose and Brandon Black. Broader covenant research draws on work by James O'Beirne (vaults), Andrew Poelstra (CAT and Schnorr tricks), and the Blockstream Elements / Liquid team whose production experience with introspection opcodes is one of the reference points for confidential-covenant design.

**AssumeUTXO.** The AssumeUTXO fast-sync model was proposed and championed by James O'Beirne. Dinero's AssumeUTXO support composes naturally with the Utreexo-in-header commitment, following the design in Bitcoin Core.

**ASERT difficulty adjustment.** The ASERT retargeting algorithm was developed by Jonathan Toomim and Mark Lundeberg in the Bitcoin Cash ecosystem. Dinero uses ASERT at a 720-block retarget interval.

**Stratum V2.** The Stratum V2 mining protocol used by Dinero's pool and miner software was developed by Braiins and the broader Stratum V2 contributor community.

**Infrastructure libraries.** Dinero depends on RocksDB (Meta Platforms, Inc., and contributors) for persistent key-value storage, zstd (Yann Collet and Meta) for proof-data compression, BLS12-381 Rust implementations by the zkcrypto project (indirectly, through Zcash crates), and standard parts of the C++ and Rust open-source ecosystems. Each of these dependencies is pinned in the respective lockfile.

**Earlier revisions.** Revision 0.1 of this paper (March 2026) acknowledged the CryptoNote lineage (Nicolas van Saberhagen, 2013), the CLSAG scheme (Brandon Goodell, Sarang Noether, Arthur Blue, 2019), RingCT (Shen Noether, 2015), and the Monero Research Lab's empirical work on decoy selection. Those credits were correct for the private-lane design described in Rev 0.1, which was not deployed. They are not carried forward into this revision because the Orchard-based private lane that actually shipped does not use those constructions.

---

Dinero is an integration project. The cryptographic and protocol-design innovations acknowledged above were created by their respective authors; Dinero's specific contribution is the combination — Utreexo in the consensus header, ML-DSA-65 at the consensus layer from block 0 with a scheme registry for further PQ schemes, Orchard as the shielded pool, Taproot and a narrow covenant model for the transparent lane, and the engineering discipline required to run those components on a live chain. Where errors remain in this document, they are the author's alone.

*— Armin Hajdarevic, November 2026.*
