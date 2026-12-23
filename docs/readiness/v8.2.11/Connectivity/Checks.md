# Dinero v8.2.11 local connectivity checks

22 December 2026 · `codex/v8211-wallet-node` · `dcd78b8c01e3b99f2734f3c4e1eca138543ea9ab`

**13 of 13 network scenarios passed.** Each scenario ran separately with real Dinero daemons on isolated regtest networks. [Measured results](Results.txt) · [My node with recorded regtest counts](My-node-regtest.png)

## What changed

- **Direct connections.** With several unusable IPv6 addresses, v8.2.10 exhausted its target slots and stayed relayed for the 60-second test. The new code keeps IPv4 available. Both peers established direct QUIC over IPv4 within 27 seconds. After the test cut off the relay, the receiving node synchronized ten more blocks, from height 3 to 13.
- **Relay fallback.** With an endpoint-dependent mapping, both peers reported a skipped attempt without timing out. The same relay connection stayed up for two minutes and carried ten more blocks. My node explains the skip.
- **Relay count.** In the same four-peer setup, two relays accepted registration. v8.2.10 reported four in `node.status`. The new build reported two, matching the registered list. A separate control reported zero confirmed routes.
- **Automatic broadcasts.** The recorded node sent zero direct address messages, three relay hints and three signed hints. The panel includes the last send time. Counts are per receiving peer since daemon startup. They record accepted sends and cannot confirm receipt. The test also observed direct address announcements on a public-facing lab node.

## Network tests

| Scenario | Result | Observation |
| --- | --- | --- |
| `DEFAULT` | Pass | Relay registration, traffic, disconnect and reconnect |
| `DIRECT_QUIC` | Pass | Direct QUIC through NAT, ten blocks synchronized |
| `DIALBACK` | Pass | Verified public addresses and withheld unverified gateway addresses |
| `COMMUNITY_RELAY` | Pass | Discovered community relays and synchronized six blocks |
| `TWO_RELAYS` | Pass | Restored two registrations within 58 seconds after one relay stopped |
| `RELAY_COUNTS` | Pass | Two confirmed routes on one node and zero on the control node |
| `PUNCH_V4` | Pass | IPv4 transfer after disconnecting the relay |
| `PUNCH_V6` | Pass | IPv6 transfer after disconnecting the relay |
| `PUNCH_DUAL` | Pass | IPv4 fallback when the advertised IPv6 routes failed |
| `PUNCH_SYMMETRIC` | Pass | Both peers skipped an incompatible mapping and kept the relay |
| `PUNCH_V4_LOSS` | Pass | IPv4 direct transfer with 5% simulated packet loss |
| `PUNCH_V6_LOSS` | Pass | IPv6 direct transfer with 5% simulated packet loss |
| `SHAPED_RELAY` | Pass | Relay with 25 ms delay, 5 ms jitter, 1% loss and a 2 Mbit/s cap |

## Desktop checks

Core passed 9/9 focused tests. Qt 6.9.1 passed 16/16 suites and Qt 6.5.3 passed 7/7 selected suites. Both macOS builds queried their bundled daemon on isolated regtest, showed a paused network with zero registrations and broadcasts, and exited cleanly. Double-resolution widget checks passed. The recorded preview replays the Linux test node's RPC readings through the Qt poller.

Additional layout examples use sample data. [Wide](My-node.png) · [Compact](My-node-compact.png) · [Relayed](My-node-relayed.png) · [Network details](Network.png)

## Scope

The network tests used Linux x86-64 network namespaces in Docker on Apple Silicon with separate routed networks and no external network access. The QUIC test daemon omitted the Orchard backend. Both local macOS builds included it. The cases are in `scripts/ci/run_relay_reachability_netns.sh`.

These results cover the tested network conditions. Separate physical ISP links, the cause of the earlier live timeouts and Intel hardware remain unverified. This was a local test of v8.2.11. No public deployment or Option B changes were made.

[Real network verification on SJ, NA, EU and the home router](Real-network-checks.md) subsequently passed five additional scenarios.
