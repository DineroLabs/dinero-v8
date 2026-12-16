# Dinero v8.2.9

This release updates Core and the desktop wallet. It preserves the existing chain rules and wallet addresses.

## Synchronization

- Core now waits for downloaded blocks to join the active chain before reporting that synchronization is complete. A replacement branch can be on disk while the node is still processing it.
- Full nodes started from a snapshot can now finish validating history past block 150,000. Core records each downloaded Orchard block on disk before telling the background validator it is available. A node that stopped at 149,999 can resume after upgrading and restarting.
- A local block file read failure now reports the affected height and block hash in the log and in `getsnapshotbootstrapstatus`. Check storage and restart after repair. Look for `history_fully_validated` to confirm that replay finished. A node can reach the network tip while background validation is still running.
- Fresh desktop installations use the full snapshot at block 198,077. The installer retains earlier recovery snapshots.
- Full synchronization avoids repeatedly walking the same downloaded branch.

## Wallet and desktop

- The desktop interface includes an updated mining display and 26 language packs.
- Wallet names with non-English characters persist across restarts. Wallets can be renamed, and Core checks for unspent notes before deletion.
- Core adds offline wallet adoption for rebuilding history in a separate full-history data directory.

## Build sources

This release establishes the baseline for future wallet upgrade and rollback tests. It uses the existing Orchard and Halo 2 implementations. The Rust dependency archive and checksum are provided for offline builds.
