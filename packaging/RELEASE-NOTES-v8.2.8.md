# Dinero v8.2.8

This follow-up release contains the wallet recovery and network fixes prepared after v8.2.7. The v8.2.7 downloads remain unchanged.

## Changes

- Orchard account recovery retries safely when a block arrives during recovery ([#1004](https://github.com/DineroLabs/dinero-v8/pull/1004)).
- Transparent wallets recover their balances from snapshot-backed chain data ([#1005](https://github.com/DineroLabs/dinero-v8/pull/1005)).
- Mobile wallet recovery bounds missing-body downloads and repeated Orchard frontier decoding while preserving exact-tip verification ([#1008](https://github.com/DineroLabs/dinero-v8/pull/1008)).
- Snapshot-backed phone wallets can begin recovery as soon as the authenticated Orchard history through the snapshot base is verified. A chain reorganization above that base no longer withdraws the wallet's verified prefix while it checks the new tip.
- Bridge nodes can return balance-only address batches with `history_count: 0`, avoiding a historical transaction scan during mobile address discovery ([#1009](https://github.com/DineroLabs/dinero-v8/pull/1009)). An upgraded bridge is required before the phone uses this fast path.
- Port mapping no longer holds up shutdown on an unresponsive router, and NAT-PMP replies are matched to the correct request ([#1000](https://github.com/DineroLabs/dinero-v8/pull/1000), [#1001](https://github.com/DineroLabs/dinero-v8/pull/1001)). The NAT-PMP cases now run in macOS and Windows CI ([#1002](https://github.com/DineroLabs/dinero-v8/pull/1002)).
- Header restoration stops printing a line for every new best header ([#1010](https://github.com/DineroLabs/dinero-v8/pull/1010)).

The iOS Orchard interface and automatic local-node handoff are being qualified separately in [DineroDPI #93](https://github.com/DineroLabs/DineroDPI/pull/93). This Core release does not imply that iOS handoff has passed its physical-device check.
