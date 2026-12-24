# Dinero v8.2.11 candidate

This release fixes Core, wallet and desktop problems found after v8.2.10. No
new activation height, address format or migration is required. Existing
wallets use the same keys and notes.

## Synchronization and node

- Improves how nodes handle blocks they cannot verify, so they keep following
  the best valid chain. All node operators should update.
- A full node restarted below block 150,000, with later blocks already
  downloaded, now connects the ordinary blocks first instead of staying at its
  old height.
- A chain switch that disconnects 100 or more blocks can now finish. Mining,
  payments and snapshot import and export stay paused until an operator runs
  `safemode.exit`. The alarm no longer waits for the built-in miner.
- `setnetworkactive false` also refuses a peer that was still in its handshake.
- A brand-new data folder opens RPC only after its short set-up pass.
- Fresh desktop installations use the full snapshot at block 210,111. The
  installer retains the earlier recovery snapshots, including block 206,275.

## Wallet

- A wallet keeps following the chain past a tracked covenant and past a
  payment it did not record itself, such as one made from another device with
  the same recovery words.
- On a command-line node, a wallet that an older full-node index cannot serve
  now refuses balance, coin, history and send requests with
  `wallet_index_upgrade_required` instead of returning the amounts it last
  had. This applies to a second or restored wallet in a folder whose index
  belongs to another wallet. Stop `dinerod`, run
  `dinerod --upgrade-wallet-index-v3 --datadir=<dir>`, then restart. The
  desktop app performs this update itself.
- The selected wallet reports its pending public balance change separately
  from maturing rewards. Confirmed balances and spending rules are unchanged.

## Mining

- `generatetoaddress` and `generate` build Orchard-format blocks once Orchard
  is active, keep rewards in the active wallet and reject invalid requests
  without advancing the tip. Pool, desktop and `dinero-miner` mining were not
  affected.

## Desktop

- Wallet actions wrap at narrow widths and larger fonts.
- My node shows actual connectivity, confirmed relay registrations and
  hole-punch outcomes. IPv4 targets are kept when IPv6 candidates fail, and
  unanswered STUN requests are retried.
- All 26 language packs are updated.

Before upgrading, keep your recovery phrase and wallet backup secure. Shut
down the old app before opening its wallet with the new version.
