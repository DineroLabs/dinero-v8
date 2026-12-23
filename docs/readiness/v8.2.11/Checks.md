# Dinero v8.2.11 desktop development checks

22 December 2026 · Apple Silicon macOS · local branch `codex/v8211-wallet-node` at `0b32c6a5640384b5f1368fd86b336af10ebe93ab`

The branch contains the isolated mining commits from #1103 at `96904f596` and four subsequent commits. The starting main branch tree at `d7ff5b4ab` matched v8.2.10. Option B and mobile code stayed separate. No remote branch, release, live node or personal wallet was changed.

## Native Qt captures

[My node](My-node.png) · [Compact panel](My-node-compact.png) · [Network controls](Network.png) · [Wallet](Wallet.png) · [Mempool](Mempool.png)

Qt rendered the screens at 2× using example responses. Peer counts, successes, names and balances are illustrative. The node reads the daemon’s counters and does not initiate connectivity probes.

## Local results

| Check | Result |
| --- | --- |
| Core | 10 of 10 selected tests passed |
| Qt 6.9.1 | 16 of 16 selected suites passed |
| Qt 6.5.3 | 7 of 7 selected suites passed |
| 2× scale | All four focused display and wallet cases passed, including narrow layouts and right-to-left checks |
| Apps | Both arm64 bundles built and passed local code signature verification. The signatures are ad hoc development signatures. |
| My node connected to the bundled daemon | All eight read requests succeeded on isolated regtest. All six tabs opened. Networking showed paused, height zero, zero peers and no hole-punch attempts. The daemon stopped cleanly. |
| Mining RPCs | Regtest crossed Orchard activation, replaced a block after restart, paid the active wallet, honored a named two-block request and refused invalid counts without moving the tip. |
| Fresh bundled wallets | Passed with the sender created first and with the recipient created first. The recipient kept 1.25000000 DIN after restart. |
| Full archive with the v3 wallet index | The public payment appeared as +1.25000000 DIN and −1.25000154 DIN including fees. Both readings cleared on confirmation. The exact final debit matched after accounting for a maturing reward. |

The pending figure is the net change from public scripts in this node’s mempool. It excludes private notes and maturing rewards. It never increases the amount available to spend. Missing or restricted readings can show “Not reported.” The existing balance and spending rules are unchanged.

## Open checks before release

- An older v2 index in a separate storage-migration fixture showed the correct pending payment and confirmed address amount, while the receiving wallet reported zero after confirmation. The v3 full-archive test and both ordinary fresh-profile tests passed. This was later traced to the v2 index serving one wallet per data folder. It was closed by a refusal that names the offline index update, described in the [verification index](README.md). No historical wallet rows were reassigned.
- The connected preview and nonzero hole-punch counters used controlled replies. No real Internet traversal, relay traffic, peer administration or live Tor change was exercised. Tests covered display, edit preservation, response handling and control wiring.
- Both Qt builds ran on Apple Silicon. Native Intel Ventura, Windows and Linux packaging and release signing remain untested for this branch. No mainnet mining or GitHub Actions ran.

[Selected test output](Results.txt)
