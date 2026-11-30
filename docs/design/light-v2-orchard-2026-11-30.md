# Light v2: verified private (Orchard) history for phones

Status: design draft, 2026-11-30. Server side: Claude (dinero-v8, branch
`claude/light-v2-server`). Phone side: Codex (iOS, Android).
Follows `verified-light-mode-2026-10-26.md` (branch
`claude/design-verified-light-mode`), whose section 6 left Orchard for a
later design. This is that design.

## 1. Problem and measures

Phones recover private history by running a full node. Codex measured an
iPhone with all block bodies already cached: about 6 minutes to verify
cached history up to the snapshot base, then a second wallet replay of
22,978 blocks. Mainnet has had exactly one Orchard bundle since activation
(height 165213), so nearly all of that work finds nothing.

Light v2 replaces the replay with a verified scan of Orchard activity only.

Measured on devices, before and after (not "time to balance"; the public
balance already comes from the bridges):

- private history recovery time from a fresh install;
- catch-up time after a restart, N blocks behind;
- bytes downloaded, storage used, battery.

Existing full-node phone users stay in their mode until Light v2 passes
device tests.

## 2. What every block already commits to (checked 2026-11-30)

- Header (128 bytes): `merkle_root`, `utreexo_root`; nothing Orchard.
- Coinbase: exactly one `DNRS` output, `OP_RETURN 0x25 'DNRS' 0x02 root32`
  (`src/consensus/state_commitment.cpp`). Consensus refuses a block whose
  root differs from the recomputed one
  (`src/daemon/services/chainstate_service.cpp` ~24050,
  `OrchardStateErrorCode::StateCommitment`).
- `root = SHA-256(preimage)`. On mainnet from 150000 the preimage is
  `DNORST02` (`orchard_catalog_commitment_activation_height` = 150000,
  `src/consensus/chainparams_impl.cpp`). It is fixed-width
  (`src/consensus/orchard_state_root.cpp`):
  constants (tx version, profiles), network code, genesis, branch id,
  activation height, legacy retirement record (epoch height, boundary
  parent, legacy root, retired value, legacy tree root/size, nullifier
  count), **height, parent hash, Orchard tree anchor, tree size, pool
  balance**, nullifier-set digest and count, anchor-set digest and counts,
  then the parent catalog digest (32 bytes).
- The txid covers the whole Orchard bundle (actions, ciphertexts, proofs,
  signatures); the merkle root is over txids. A merkle branch proves a
  transaction and its full bundle are in a block.
- Mainnet sample (local node, read-only): `DNRS` encoding 2 present at
  150000, 150001, 165212, 165213, 165214, 170000 and the tip 175141;
  encoding 1 at 149999. An empty block is 437 bytes.

Not committed in a provable way: nullifier membership (flat digest), past
anchors (flat digest). Not needed by the contract below.

## 3. Verification contract (what the phone checks)

### 3.1 Header chain
Unchanged from the October design: phone validates headers (linkage, exact
ASERT bits, PoW, MTP, chainwork) from a pinned checkpoint, and takes the
best tip agreed by at least two bridges. Existing code: iOS
`HeaderChainValidator.swift`; Android `light/HeaderChain.kt`, `Asert.kt`.

### 3.2 State point S(h)
Server returns for height h: the coinbase transaction, its merkle branch,
and the DNRS preimage. Phone accepts S(h) only if all hold:

1. the branch links the coinbase txid (index 0) to `merkle_root` of the
   header at h on the validated chain;
2. the coinbase has exactly one DNRS output with encoding 2;
3. `SHA-256(preimage) == root` from that output;
4. the preimage starts with `DNORST02`, its height is h and its parent
   hash is the header's previous-block hash;
5. its domain fields (network, genesis, branch id, activation height,
   retirement record) equal constants pinned in the app.

S(h) then gives an authenticated anchor A(h), tree size N(h), pool
balance and nullifier count C(h). Android `light/FilterVerifier.kt`
already checks a coinbase commitment through a merkle branch; same pattern.

### 3.3 Range scan (a, b]
Phone holds a verified S(a) and the tree frontier F(a) with
`root(F(a)) == A(a)` and `size(F(a)) == N(a)`. At activation (150000)
F is the empty tree: no download needed.

Server returns every transaction with an Orchard bundle in blocks a+1..b,
each with height, block hash, position in the block and merkle branch,
plus S(b). Phone:

1. checks each branch against its header (and that positions increase
   within a block);
2. parses each bundle and appends every action's `cmx` to F in chain
   order (block, transaction position, action order);
3. requires `root(F) == A(b)` and `size(F) == N(b)`;
4. requires the number of nullifiers seen to equal `C(b) - C(a)`.

**Why this proves completeness, including spends.** The note tree is an
append-only commitment to every `cmx` in order, so leaving out, adding,
changing or reordering any action changes the root. Each action carries
its nullifier, ciphertext and `cmx` together inside the txid, so a
complete set of actions is also a complete set of nullifiers and
ciphertexts. A server cannot hide a spend or a payment in this scheme.

A range with `N(a) == N(b)` had no Orchard activity (every action adds one
leaf): two state points, no transactions.

What a server can still do: refuse to answer (liveness; the phone tries
another bridge) or serve an old tip (stopped by 3.1: b must be on the best
header chain).

### 3.4 Wallet work on the phone
- Trial-decrypt each action with the account's incoming viewing keys; a
  decrypted note must recompute to the same `cmx`.
- Keep a witness for each own note by appending later `cmx` values (the
  backend's `WalletWitness` append logic). The phone sees every leaf, so
  no server witness is needed.
- An own note is spent when its nullifier appears in a scanned action.
- Spend anchor: A(h) from a verified state point the phone holds.

## 4. Resume point and reorgs

Saved checkpoint: `{h, block_hash, S(h) preimage, F(h), own notes and
witnesses}`, written after each verified range.

- Restart: confirm `block_hash` is on the best header chain and
  `root(F(h)) == A(h)`; continue scanning from h. No replay.
- Reorg: keep the last few checkpoints (for example tip-10, tip-100,
  every 1000 blocks). Roll back to the newest whose `block_hash` is still
  on the best header chain and scan forward. DNRS binds the parent hash,
  so a checkpoint belongs to one chain.
- Checkpoints are written only for heights at least K below the tip
  (K = 6 proposed) so a short reorg never removes the newest one.

## 5. Server endpoints (v1)

Read-only, deterministic, no wallet state, no keys. Same login as today's
bridge methods. Not in v8.2.8; deployed to the bridges after it.

| Method | Params | Returns |
|---|---|---|
| `blockchain.orchard.statepoint` | `height` | height, block hash, coinbase hex, coinbase merkle branch, DNRS preimage hex |
| `blockchain.orchard.range` | `from`, `to` (exclusive from) | Orchard transactions in (from, to]: height, block hash, position, merkle branch, raw tx hex; plus `statepoint(to)`. Bounded by size; returns `next` when cut |

Server reads stored blocks in the range and selects transactions that
carry an Orchard bundle; today this is cheap (empty blocks are 437 bytes).
The preimage is rebuilt from stored state at h. The node keeps the Orchard
state only for the tip, so `statepoint` for a past height needs either the
per-block undo walk or a new per-height index. This is a server-side
lookup issue only; the phone check does not change.

Tests (server): statepoint preimage hashes to the coinbase DNRS on a
regtest chain with Orchard spends and on a mainnet block; range output
reproduces the anchor and size at `to`; neuter checks: dropping one
transaction, one action or reordering two makes the phone-side check fail.

## 6. Phase 2 (only when needed)

- Per-height frontier index so a wallet born later starts from S(birth)
  instead of 150000. Trigger: Orchard volume makes the scan from 150000
  noticeably slow.
- Compact action format (cmx, ephemeral key, ciphertext prefix, nullifier)
  instead of full transactions. It is only safe with full-transaction
  fetch for blocks where the phone finds its own notes, because the
  ciphertext is not authenticated by the tree root. Trigger: full
  transactions dominate bytes downloaded.
- Pending incoming private payments (mempool). The current app shows
  pending incoming payments; Light v2 v1 does not. This is a visible
  regression to accept or solve before release.

## 7. Open items

1. Which method phones use to submit a locally proved transaction, and
   whether it is allowed on the bridges.
2. Whether the bridges run `--rpc-readonly`; if so the two new methods go
   on the allowlist (`include/daemon/rpc_readonly_policy.h`).
3. Pin the mainnet retirement-record constants in the apps (extract from
   `statepoint` at 150000 and check against the source).
4. Separate from Light v2 (reported to the owner on its own): the
   WebSocket JSON-RPC path does not apply the read-only allowlist.
