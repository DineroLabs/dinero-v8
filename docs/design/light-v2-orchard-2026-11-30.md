# Light v2: verified private (Orchard) history for phones

Status: design draft, 2026-11-30; revised the same day after Codex's
review (trust wording, v1 stays full transactions, activation boundary,
historical lookup and paging, pending payments). Server side: Claude (dinero-v8, branch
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

Pending incoming private payments: the current app shows them and the
normal Light v2 release must too. A Light v2 pilot may leave them out only
as an explicit opt-in with a clear notice.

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
`root(F(a)) == A(a)` and `size(F(a)) == N(a)`.

Start of history: the Orchard frontier is empty before the network's
activation height H (mainnet 150000, from the pinned chain parameters).
The first scan is the range (H-1, b]: it starts from the empty frontier
with size 0 and nullifier count 0, and block H is scanned like any other
block. The phone never assumes a range is empty because mainnet happens to
be quiet; emptiness is only ever concluded from two verified state points
with equal tree size.

Server returns every transaction with an Orchard bundle in blocks a+1..b,
each with height, block hash, position in the block and merkle branch,
plus S(b). Phone:

1. checks each branch against its header (and that positions increase
   within a block);
2. parses each bundle and appends every action's `cmx` to F in chain
   order (block, transaction position, action order);
3. requires `root(F) == A(b)` and `size(F) == N(b)`;
4. requires the number of nullifiers seen to equal `C(b) - C(a)`.

**What this proves, and what it does not.** Core appends exactly one
`cmx` and records exactly one nullifier per action
(`src/consensus/orchard_state_transition.cpp:76`). The note tree is an
append-only commitment to every `cmx` in order, so for the header chain
the phone validated, leaving out, adding, changing or reordering any
action changes the root. Each action's nullifier, ciphertext and `cmx`
travel together inside the txid, so a complete set of actions is also a
complete set of nullifiers and ciphertexts.

Accurate claim: **no single server can hide an Orchard action (payment or
spend) from the header chain the phone validated.** This is not full
validation. The phone checks headers and these commitments, not every
consensus rule of every block (proofs, value balance, double spends). It
relies on the most-work chain being valid, as any light wallet does.

A range with `N(a) == N(b)` had no Orchard activity (every action adds one
leaf): two state points, no transactions.

What a server can still do: refuse to answer (liveness; the phone tries
another bridge) or serve an old tip (stopped by 3.1: b must be on the best
header chain). Several servers colluding with most of the hashpower is
outside what a light wallet can detect.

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
| `blockchain.orchard.range` | `to_hash`, `cursor` | One page of Orchard transactions on the chain ending at `to_hash`: height, block hash, position, merkle branch, raw tx hex; `next` cursor, or `statepoint(to)` on the last page |

### 5.1 Historical state points

The node stores the Orchard state for the tip only, but keeps what is
needed to rebuild any past one:

- per-block undo `O1U<block>` with the state before and after the block
  (`ChainDB::getOrchardUndoParent`), never pruned outside a disconnect;
- each nullifier's owning block `O1N<nf>`;
- the immutable catalog record per block
  (`ChainDB::getOrchardCatalogState(block_hash)`), which gives the parent
  catalog digest in the DNORST02 preimage;
- the legacy retirement record (fixed after activation).

v1 lookup: a **statepoint table** in server memory, keyed by block hash.
Built once by walking the undo chain from the tip back to activation, then
extended on each connected block and trimmed on each disconnect. For each
height it rebuilds the preimage (state, nullifier and anchor sets as of
that height, parent catalog digest) and **checks SHA-256 of it against the
coinbase DNRS of that block before storing it**. An entry that does not
match is never served; the method answers `statepoint_unavailable` and
logs it. A bug in the rebuild can make the server refuse, never lie.

Size: about 0.5 KB per block, about 13 MB for today's 25,000 Orchard
heights. Cost: the set digests are flat hashes over the whole set, so each
height costs time proportional to the set size, the same cost consensus
pays per block today. Fine while Orchard is quiet.

Successor, when needed: write the preimage per block at connect time.
That touches the consensus connect path and is a separate, owner-approved
change.

### 5.2 Paging and chain binding

- A request names the chain by `to_hash` (the block the phone wants to
  scan to). The server answers only if `to_hash` is on its active chain;
  otherwise `chain_mismatch`, and the phone retries with its current best
  header.
- The cursor is `{height, block_hash, position}`: the block and
  transaction position where the next page starts. The first cursor is
  `{a+1, hash(a+1), 0}`. The server checks the cursor block is on the same
  chain as `to_hash`; otherwise `chain_mismatch`.
- A page ends at a transaction boundary and may stop in the middle of a
  block; the next cursor then points to the same block and the next
  position. A page always carries at least one whole transaction, so a
  very large transaction is never split or skipped.
- The page size limit is in bytes (proposal: 1 MB), plus a block-count
  limit for long empty stretches.
- The phone checks that positions strictly increase within a block and
  heights never go backwards across pages. The completeness check at the
  end of the range (section 3.3) catches any page that skipped data,
  whatever the cause.
- If the chain reorgs between pages, the server answers `chain_mismatch`
  and the phone resumes from its last saved checkpoint on the new chain.

Tests (server): statepoint preimage hashes to the coinbase DNRS on a
regtest chain with Orchard spends and on a mainnet block; range output
reproduces the anchor and size at `to`; neuter checks: dropping one
transaction, one action or reordering two makes the phone-side check fail.

### 5.3 Wire format (as implemented on `claude/light-v2-server`)

Byte order: block hashes are in the display order of `getblockhash`. Branch
siblings, `root` and all `*_hex` byte strings are raw (internal) order.
Branches are leaf-to-root siblings of the tree `ComputeTransactionMerkleRoot`
builds (an odd layer pairs its last node with itself); fold with
`index & 1 ? H(sibling, node) : H(node, sibling)`, `H` = double SHA-256.

`blockchain.orchard.statepoint {"height": h}` returns

    {height, block_hash, coinbase_hex, coinbase_branch[], preimage_hex, root}

`blockchain.orchard.range {"to_hash": B, "cursor": {height, block_hash, position}}`
returns

    {to_hash, transactions: [{height, block_hash, position, tx_hex, branch[]}],
     next: {height, block_hash, position} | null,
     statepoint: {...}            // only when next is null: state at to_hash}

The first cursor of a scan from the start of history is
`{H, hash(H), 0}` (H = activation height); a resume is `{a+1, hash(a+1), 0}`.

Errors carry `error.data.light_error`: `chain_mismatch` (a named block is not
on this node's active chain, or the height is outside stored Orchard
history), `invalid_request`, `statepoint_unavailable` (the rebuilt preimage
did not match the coinbase; the server refuses rather than guess),
`unavailable`.

On a node started from an authenticated v6 snapshot, state points and
ranges start at the imported base. Older Orchard requests return
`unavailable` even after background validation. A phone needing that
prefix must use an archival source and preserve its last verified
checkpoint. The server never shortens the range silently. Only the exact
state authenticated at startup can end the backward walk early. A missing
undo above the base is still an error. Each reconstructed state must
match its own block commitment.

On 2026-12-19, a cold local copy of the fully validated mainnet snapshot
at 202485 served tip 202865 in 3.22 ms under the chain lock. The first
request covered 380 undo records, not the full archive. Both a point and
a range below the base returned `unavailable`. No peers were connected.

Preimage offsets (little-endian integers), shared by `DNORST01` (356 bytes)
and `DNORST02` (388 bytes, mainnet from 150000; the last 32 bytes are the
parent catalog digest): magic 0..8, height 184 (4), parent hash 188 (32),
anchor 220 (32), tree size 252 (8), pool balance 260 (8), nullifier count
300 (8). The phone requires the format its pinned chain parameters select
for the height, and reads fields only after `SHA-256(preimage) == root`
and the coinbase DNRS equals `root`.

Server cost: per-block Orchard states are cached in memory under the chain
lock and refreshed incrementally (one undo record per new block; a reorg
replaces the entries above the fork). Measured 2026-12-01 on a clone of a
mainnet chain database at tip 175386 (25,387 Orchard heights): the first
request after start walks the whole history in 49 ms; a repeat at the same
tip takes 0.005 ms; the nullifier-set scan (2 nullifiers) 0.06 ms; the cache
holds about 4 MB. Each state point still hashes the full nullifier set,
which grows with Orchard use; the per-block preimage index (5.1) replaces
that when needed.

## 6. Phase 2 (only when needed)

- Per-height frontier index so a wallet born later starts from S(birth)
  instead of 150000. Trigger: Orchard volume makes the scan from 150000
  noticeably slow.
- Compact action format (cmx, ephemeral key, ciphertext prefix, nullifier)
  instead of full transactions. **Not designed yet, and not safe as
  sketched before.** The tree root authenticates only `cmx`. Nullifiers
  and ciphertexts in a compact format are not bound to it, so fetching
  full transactions only where the phone finds an incoming note would
  miss spends. A compact format needs a proof binding every action
  (nullifier and ciphertext included) to the committed state before it
  can replace full transactions. v1 stays on full transactions. Trigger
  to revisit: full transactions dominate bytes downloaded.
- Pending incoming private payments (mempool), required for the normal
  release (see section 1).

## 7. Open items

1. Which method phones use to submit a locally proved transaction, and
   whether it is allowed on the bridges.
2. Whether the bridges run `--rpc-readonly`; if so the two new methods go
   on the allowlist (`include/daemon/rpc_readonly_policy.h`).
3. Pin the mainnet retirement-record constants in the apps (extract from
   `statepoint` at 150000 and check against the source).
4. Separate from Light v2: `src/daemon/ws/ws_server.cpp` (JSON-RPC over
   WebSocket) does not apply the read-only allowlist. It is not wired into
   the current CMake build (`CMakeLists.txt` ~920); the compiled WebSocket
   code only handles subscriptions. On SJ (2026-11-30) dinerod listens
   only on 127.0.0.1:20998 (RPC) and 20999 (P2P). Close the gap before
   anyone wires that path in.
5. Public access path (checked on SJ): nginx (`seed2.dinerolabs.org`,
   per-IP limit) to `dinero-rpc-guard.py` (127.0.0.1:20990), which holds
   the RPC login and **blocks a fixed list of methods, letting everything
   else through**. The two new methods pass it unchanged. Because the
   guard calls dinerod with full credentials, dinerod's own admin and
   read-only lists do not protect the public path.
