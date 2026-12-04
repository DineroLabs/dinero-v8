# Plan status

This index records which of these plans shipped. Each status was checked against `dinero-main` on 2026-12-03, by finding the code a plan says it creates or the PR that delivered it. The plan files stay where they are so their relative links keep working.

The statuses are:
- **Shipped**: the work is on `dinero-main`. The plan is kept as history.
- **Unsure**: the work lives outside this repository, or the plan is a checklist whose completion the repository can't show.
- "Sanity" files are verification logs for the plan next to them.

## Shipped

| Plan | Evidence on dinero-main |
|---|---|
| 2026-05-22-quic-session-single-thread-ownership | #125; `quic_session.h` documents the owning thread |
| 2026-05-23-relay-hints-lifecycle-phase1a | `include/network/relay_hints_eviction.h` |
| 2026-05-24-daemon-dashboard-rpcs-plan (+ sanity) | #140; `include/rpc/rpc_dynamic_p2p_handlers.h` |
| 2026-05-24-my-node-dashboard-mvp-sanity | #139 |
| 2026-05-24-my-node-dashboard-phase2a-sanity | Phase 2a widgets; #146 builds on them |
| 2026-05-24-my-node-dashboard-phase2b-qt-plan (+ sanity) | #146; `qt/src/discoverysection.cpp` |
| 2026-05-24-relay-hints-list-rpc-plan (+ sanity) | #144; `include/rpc/rpc_relay_hints_handlers.h` |
| 2026-05-25-my-node-dashboard-phase3-plan | `qt/src/topologysection.cpp`, `qt/src/dashboardactioncontroller.cpp` |
| 2026-05-27-trustless-light-client-shielded-m2-plan (+ sanity) | `src/consensus/shielded/shielded_output_feed.cpp` |
| 2026-05-27-trustless-light-client-shielded-m3-plan | Daemon side: #164 (`shielded.witness.by_index`); the iOS side is in DineroDPI |
| 2026-05-27-trustless-light-client-shielded-m3-prover-ios-plan | Daemon side: `include/shielded_prover_kit/shielded_prover_kit.h`; the iOS side is in DineroDPI |
| 2026-05-27-trustless-light-client-shielded-m3-proverkit-sanity | `src/test/shielded_prover_kit_tests.cpp` |
| 2026-06-07-wallet-consolidate-rpc | `wallet.consolidate` in `src/rpc/methods_wallet_context.cpp` |
| 2026-06-09-assumeutxo-fatal-state-machine | `include/daemon/services/assumeutxo_lifecycle.h` |
| 2026-06-10-assumeutxo-body-backfill | History-backfill requests in `block_download_scheduler.h` |
| 2026-06-10-assumeutxo-replay-engine | #270; `include/consensus/utxo_set_digest.h` |
| 2026-06-11-assumeutxo-mode-exit | `PromoteValidatedHistory` in the chainstate service |
| 2026-07-30-windows-static-libcurl-openssl357 | `cmake/VendoredCurl.cmake` |
| 2026-08-05-docker-node-image | `Dockerfile`, `.github/workflows/docker-publish.yml` |
| 2026-08-06-fleet-watcher | `tools/fleet-watcher/engine.py` |
| 2026-08-06-reorg-event-feed | `include/daemon/reorg_log.h`; `reorg.status` |
| 2026-10-25-reachability-01-build-gate | `cmake/RequireReachabilityStack.cmake` |
| 2026-10-25-reachability-02a-quic-peer-transport | `include/network/quic_endpoint.h` |
| 2026-10-25-reachability-02b-dialback-ipv6-nat | `include/p2p/nat_classifier.h`, `include/p2p/self_reachability.h` |
| 2026-10-25-reachability-03-community-relays | `include/p2p/relay_hint_v2.h` (landed through a later PR) |
| 2026-10-27-reachability-04-hole-punching | `include/p2p/hole_punch.h` |
| 2026-10-29-wallet-node-separation | `include/wallet/node_interfaces.h`; `separation-gates.yml` |
| 2026-11-01-mempool-separation | `include/daemon/mempool_chain_view.h`; `mempool-library-gates.yml` |

## Unsure

| Plan | Why |
|---|---|
| 2026-05-26-trustless-light-client-shielded-m1-plan (+ sanity) | All of its files are in the DineroDPI repository |
| 2026-08-06-fleet-watcher-followups | Deferred review items and host-side checks; the repository can't show whether they were done |
