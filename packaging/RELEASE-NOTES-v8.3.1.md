# Dinero v8.3.1

If you run a version older than 8.3.0, update before block **250,000**. Both
8.3.0 and 8.3.1 support the scheduled change to the private pool. This release
keeps the activation height and the rules for private payments unchanged.

## Desktop wallets

- The Overview shows six peers at a time. Scroll to see more, or zoom the
  network map in My Node. Peer names are optional. A nickname alone cannot
  prove who operates a node.
- The wallet shows more information during startup. Private balances become
  available sooner after a restart.
- Wallet recovery includes a way to bring an older private address into a new
  wallet. The desktop app also avoids retrying a restore automatically.
- Peers can reconnect after a disconnect. Sending large messages over slow
  connections and shutting down with active peers are more reliable.

## Pools and swap watchtowers

Nodes relay signed pool and watchtower listings. Check the operator and
service key before approving a service. Seeing a listing never grants it
access to a wallet. The desktop wallet offers DineroTX for swap monitoring.
You can also choose a separate backup watchtower.

## Installation and recovery

The new full snapshot starts at block **222,237**. Fresh installations can
catch up from that block while the node verifies earlier history in the
background. Desktop packages retain the exact older snapshots needed to
resume interrupted validation. Only the new snapshot and its verification
files appear on this release page.

For the steps to update existing private coins after block 250,000, read the
[v8.3.0 upgrade notes](https://github.com/DineroLabs/dinero-v8/releases/tag/v8.3.0).
The new private pool has not had an independent cryptographic review.
