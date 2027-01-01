# Network participation in Dinero

Dinero is not a wallet that talks to a few servers. Every `dinero-qt` /
`dinerod` instance ships with a real embedded P2P node, and that node
participates in the network — regardless of whether the user is mining,
hosting a public relay, or simply running the GUI to check a balance.

This document defines the three independent tiers of network behaviour
the codebase is organized around. Reviewers and contributors should keep
these tiers conceptually separate when reading code, naming fields, and
writing user-facing copy.

## Tier 1 — Full P2P node (always on)

Every Dinero node:

- Connects to peers via outbound dialing and listens for direct inbound.
- Validates the chain — headers, blocks, transactions — under consensus.
- Relays valid blocks and transactions to its peers.
- Gossips peer addresses (BIP155 `addr_v2`).
- Persists learned addresses and selects diverse community peers from AddrMan;
  fixed IPs and DNS seeds are bootstrap/recovery sources, not permanent slots.
- Attempts UPnP / NAT-PMP port mapping when enabled.
- Runs STUN to discover its public reachable address.
- Carries the `NODE_NETWORK` + `NODE_DINERO_V2` (`1 << 27`) service bits.

None of this is gated on mining, on the `p2p.relay=*` setting, or on
operator opt-in. If you launched the daemon, you are a P2P participant.

### Optional public name

To show a nickname to connected peers, add `p2p.name=Archive West` to
`dinero.conf` or start the daemon with `--p2p.name="Archive West"`.
Use up to 24 ASCII letters, digits, underscores, hyphens or single spaces
between words. Omit the option or leave it empty to keep the default
client string. Restart the daemon to change or remove the name.

Peers receive the name in the version handshake and can see it in
`getpeerinfo` under `subver`. Check your own string with `getnetworkinfo`.
Choose a name you are comfortable associating publicly with your address.
The desktop wallet reserves SJ, NA and EU1 for its known server addresses.
It ignores nicknames that claim these labels or replace the wallet's own
connection labels. Other nicknames appear with a short form of the peer's
proven node ID. The raw client string is still available in diagnostics.
Anyone can copy a nickname. A short ID only helps distinguish entries
visually. Verify the expected full node ID and
`identity_proven` when identity matters. The name has no role in discovery,
peer selection, service approvals or consensus.

## Tier 2 — NAT-fallback target (default on, never depends on mining)

If direct inbound fails — the router won't open port 20999, CGNAT is in
the way, UPnP didn't help — the node automatically registers with
already-connected relay peers (`NODE_RELAY = 1 << 26`) so other peers can
dial it through them. This is the `MaybeAutoRegisterWithRelays` path.

A non-mining wallet behind NAT therefore stays reachable for inbound
peer connections via relay tunnels, just like a public-IP node. From the
rest-of-network perspective, the only difference is one extra hop.

The behavior turns off automatically if direct inbound is observed or a
live router mapping is advertised, or when an operator pins the
relay list explicitly via `relayregister=`. It does NOT depend on mining
state.

Automatic router mappings are lifecycle-managed: failed discovery retries,
successful leases renew before expiry, stale advertisements are withdrawn,
and shutdown removes the mapping cleanly. Official desktop builds must include
both mapping backends where supported and the encrypted QUIC relay transport,
so a compile-time omission cannot silently remove both inbound paths.

### Reading My node in v8.2.11

**Relay fallback** counts the live registrations in
`getnetworkinfo.relay.registered`. The same count appears in
`node.status.reachability.registered_relays`. A peer can offer relay service
without carrying this node. For example, four relay-capable peers can yield
two confirmed registrations. `reachable_via_relay` requires networking to be
active, at least one confirmed registration and relay transport support.
Only an actual connection demonstrates that a remote peer used that route.

**Automatic broadcasts** shows outgoing messages since this daemon started.
Each successful handoff to a peer counts once, even when a message lists
several endpoints. A failed send or forwarding someone else's announcement
does not count. The values are available under `broadcasts` in both
`getnetworkinfo` and `node.status`.

| My node | RPC field | Meaning |
| --- | --- | --- |
| Direct | `direct_messages` | Messages advertising this node's own addresses |
| Relay hints | `relay_messages` | Messages listing routes through registered relays |
| Signed hints | `signed_relay_messages` | Signed announcements of those routes |
| Last sent | `last_sent_at` | Unix seconds of the latest send, or zero before the first send |

A home node can have zero direct announcements and still advertise its
relay routes. These counters cannot confirm delivery. Older daemons that
omit the counters show “Not reported”.

**Hole punching** shows successful direct upgrades out of all exchanges
since startup, including skips. Advanced details shows the most recent
skip reason from `getnetworkinfo.hole_punch.last_skip_reason`. A missing
address, different IP families, a shared public IPv4 address or an
endpoint-dependent mapping can leave no usable pair. Both nodes then
keep the relay and back off without waiting for a timeout. When both
families are usable, at most two of the three targets are IPv6 so IPv4
remains available if IPv6 fails. The relay remains in use until a direct
connection has proved the expected peer identity.

## Tier 3 — Public relay operator (opt-in)

A subset of nodes *are* the relay — they accept dial-through
RELAY_CONNECT messages from other NAT'd peers and forward their
encrypted (QUIC) traffic. In `auto` this happens without any setting on
a node that other nodes have dialed back (verified reachable) or that is
mining: those are the nodes a NAT'd peer can actually reach. Hard caps
bound what relaying costs, and the operator can always turn it off.

The `p2p.relay` config flag controls Tier 3 only:

| `p2p.relay` value | Tier 3 behavior |
| --- | --- |
| `1` / `on` / `true` | Tier 3 on, always. Operator-pinned. |
| `0` / `off` / `no` | Tier 3 off, always. Hard opt-out. |
| `auto` (default, unset) | Tier 3 on while the node is dial-back verified reachable, or while the auto-mode flag is engaged. |

The owner-facing `network.setrelayservice` RPC and Command-K panel add a durable
operator policy above that runtime trigger: **Off**, **Automatic — recommended**,
or **Custom**. Automatic uses the home-relay caps (8 concurrent circuits,
200 KB/s aggregate relay bandwidth, 20 GB per calendar month kept across
restarts in `<datadir>/relay_quota`, two circuits per peer, a 30-minute circuit
lifetime, and six requests per peer per minute). New circuits are refused while
the node is syncing (still at genesis, or more than 6 blocks behind its best
validated header — peers' claimed heights never count) or once the month's
quota is used; open circuits finish. While it can't serve, a relay also stops
confirming registrations and answering their pings, so NAT'd nodes move to
another relay. A NAT'd node keeps two relays on different networks; fleet
relays hold the slots until two community relays have confirmed.
`getnetworkinfo.relay` reports `quota_month_bytes`, `quota_month_limit` and
`paused_reason`. Custom values are validated
against hard ceilings before being persisted. Disabling this Dinero-only relay
service rejects new relay registrations and circuits without disabling ordinary
P2P or existing outbound recovery paths. Both mutation RPCs are admin-only;
cookie-authenticated local Dinero Qt is an admin session, while `--rpc-readonly`
sessions cannot change them.

In `auto`, verified reachability is the main trigger: once peers on at
least two different networks have dialed this node back (see
`getnetworkinfo.self_reachability`), it relays; when verification
lapses, it stops taking new circuits. An operator `externalip` counts as
reachable too. **Off** in `network.setrelayservice`, or `p2p.relay=0`,
always wins.

The auto-mode flag (`P2PService::relay_active_`, exposed as
`getnetworkinfo.relay.active`) is the second trigger, engaged by
`mining.start` / `mining.stop` (a mining node moves more value, so the
incremental relay cost pays for itself). The lever is general,
not mining-specific — future triggers (operator dashboard opt-in,
spare-bandwidth heuristic, scheduled hours, etc.) can engage the same
flag via `P2PService::SetRelayActive(true)` without protocol or RPC
changes.

The dedicated RPC `mining.setrelayactive` lets external miners (the Qt
embedded miner, mining pools) drive the auto-mode flag directly,
because they bypass `mining.start` by talking to `getblocktemplate` /
`submitblock`. Despite the namespace, that RPC is the supported general
way to toggle the Tier 3 auto-mode lever from outside the daemon; new
non-mining callers should use it.

## What this means for naming

Tier 3 is the only tier that has a config flag. Tier 1 and Tier 2 are
unconditional and don't need one. As a result:

- "Mining relay" is not a thing. The relay role is general, not mining-
  bound. Code, comments, log lines, RPC fields, and UI strings should
  not imply otherwise. Where the historical name `mining_relay_active`
  remained in the codebase as of v8.0.0-rc12, it was a misleading legacy
  identifier for the Tier 3 auto-mode toggle — renamed in this commit's
  ancestor.
- "Network participation" describes Tier 1 (and is always on).
- "Reachability" / "NAT fallback" describes Tier 2 (and is always on).
- "Public relay role" / "relay operator" describes Tier 3 (and is the
  opt-in piece).

When in doubt: name fields by what they *do*, not by what triggered them.
`relay_active` (what state the relay role is in) is correct;
`mining_relay_active` (what triggered the state) is wrong.

## Why the encrypted relay data plane belongs here

The relay role only makes sense if the relay can carry inner P2P
traffic for other peers without seeing it in cleartext (otherwise the
relay sees every transaction your wallet broadcasts). That property is
delivered by the QUIC-encrypted relay data plane: each circuit is a
client-server QUIC session terminating at the originator and target,
keyed on the relay-issued `circuit_id`. The relay forwards opaque
encrypted datagrams; the dineroid identity exchange runs inside the
encrypted stream as the trust anchor.

This is why Tier 3 is safe to be default-on for any operator who
chooses to enable it, and why running a public relay does not turn a
node into a surveillance choke point.
