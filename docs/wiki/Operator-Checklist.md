# Operator Checklist

Use this checklist before calling a node production-ready.

## Node Identity

- Hostname and public IP are known.
- Node role is clear: seed, RPC, bridge, explorer backend, miner, or pool.
- Release version is recorded.

## Network

- P2P port `20999` is reachable when the node should accept peers.
- RPC is not publicly exposed without TLS/auth/proxy controls.
- DNS points to the intended host.
- TLS certificates are valid for public HTTPS/RPC endpoints.

## Chain Health

- **At network tip:** Confirm the expected active height and block hash against
  the fleet (compare hashes at the same height). A current tip is not proof
  that historical replay has finished.
- **Historical validation complete (when required by the node's role):**
  On a snapshot-bootstrapped node, run `getsnapshotbootstrapstatus` against the
  same instance. Check that `snapshot_bootstrap.history_fully_validated` is
  `true` and `snapshot_bootstrap.fatal` is `false`. A missing flag or failed
  RPC is not proof of completion. Recheck after a restart before treating the
  node as fully history-verified. For a node validated from genesis, verify
  completion of its normal sync instead of requiring a snapshot-replay flag.
  This gate is separate from serving historical blocks; check that the node
  actually retains the data its role requires.

  On a local host with `jq`, replace the example path with the running node's
  data directory. A successful check prints `true`:

  ```bash
  dinero-cli -datadir=/path/to/dinero-data getsnapshotbootstrapstatus |
    jq -e '(.result // .).snapshot_bootstrap | .history_fully_validated == true and .fatal == false'
  ```

- Peer count is healthy.
- Disk usage has enough runway.
- Logs are persisted to disk or another durable sink.

## Bridge/Proof Serving

For bridge nodes:

- Historical blocks are available if the node is expected to serve from genesis.
- Bridge/proof service is advertised and reachable.
- Mobile clients can request and receive Utreexo block/proof payloads.
