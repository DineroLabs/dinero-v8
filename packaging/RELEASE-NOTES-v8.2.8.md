# Dinero v8.2.8

This Core and desktop release contains the fixes merged after v8.2.7.

## Upgrade before Orchard anchor activation

The mainnet Orchard anchor rule starts at **block 180,000**. Pool operators and miners should upgrade to v8.2.8 before that height. The node already refuses unknown anchors in transaction relay; block validation enforces the rule from the activation height ([#1036](https://github.com/DineroLabs/dinero-v8/pull/1036)).

## Changes

- Full nodes prove an Orchard branch switch from the fork block. On a copy of current mainnet data, a two-block stale-branch switch fell from about 13 minutes to about 1.5 seconds ([#1045](https://github.com/DineroLabs/dinero-v8/pull/1045)).
- Orchard account recovery retries when delivery changes the catalog during recovery ([#1004](https://github.com/DineroLabs/dinero-v8/pull/1004)). Compact-v6 phone recovery extends beyond block 170,000, with bounded replay work and balance-only bridge scans ([#1005](https://github.com/DineroLabs/dinero-v8/pull/1005), [#1008](https://github.com/DineroLabs/dinero-v8/pull/1008), [#1009](https://github.com/DineroLabs/dinero-v8/pull/1009)).
- Port mapping no longer holds up shutdown on an unresponsive router, NAT-PMP replies are matched to the correct request, and the NAT-PMP cases run in macOS and Windows CI ([#1000](https://github.com/DineroLabs/dinero-v8/pull/1000), [#1001](https://github.com/DineroLabs/dinero-v8/pull/1001), [#1002](https://github.com/DineroLabs/dinero-v8/pull/1002)).
- Header restoration stops printing a line for every new best header ([#1010](https://github.com/DineroLabs/dinero-v8/pull/1010)).

The Light v2 phone path and automatic local-node handoff are still being qualified separately. This Core tag does not claim that those mobile flows are ready.
