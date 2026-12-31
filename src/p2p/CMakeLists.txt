# Live P2P/network sources compiled into dinero_core.
# This file is included from the repository root so paths remain root-relative.

set(DINERO_CORE_P2P_SOURCES
  # P2P layer
  src/p2p/peer_scoring.cpp
  src/p2p/peer_quality.cpp
  src/p2p/peer_governor.cpp
  src/p2p/connection_manager.cpp
  src/p2p/rate_limiter.cpp
  src/p2p/network_limits_monitor.cpp
  src/p2p/block_download_scheduler.cpp
  src/p2p/headers_first_sync.cpp
  src/p2p/compact_block.cpp
  src/p2p/addrman.cpp
  src/p2p/addr_v2.cpp                # NAT traversal Phase 1A.2: BIP155 typed addr gossip
  src/p2p/peer_manager_posix.cpp

  # Network glue used by the daemon core
  src/network/network_invariants.cpp
  src/network/port_mapper.cpp
  src/network/udp_socket.cpp         # NAT traversal Phase B1: UDP socket facility
  src/network/quic_transport.cpp     # NAT traversal Phase B2: guarded ngtcp2/QUIC transport foundation
  src/network/quic_session.cpp       # NAT traversal Phase B2: encrypted ngtcp2 session driver
  src/network/quic_endpoint.cpp      # Direct QUIC peers: one UDP socket on the P2P port, many sessions
  src/p2p/self_reachability.cpp      # Dial-back: which of our addresses peers proved they can dial
  src/p2p/relay_hint_v2.cpp          # relayhn2: target-signed, forwardable relay hints
  src/p2p/service_directory.cpp
  src/p2p/nat_classifier.cpp         # RFC 4787 NAT mapping from STUN answers on the P2P port
  src/p2p/hole_punch.cpp             # Relay-coordinated hole punching: pairing, roles, backoff
  src/network/stun_client.cpp        # NAT traversal Phase C1: STUN public-IP discovery
  src/network/relay_registry.cpp     # NAT traversal Phase C3: NAT'd peer registry on relay nodes
  src/network/relay_tls_keypair.cpp  # Self-signed cert+key for the QUIC relay TLS layer
  src/network/relay_hints_eviction.cpp  # Phase 1a: pure eviction-policy helpers (TTL + failure counter)
  src/daemon/p2p_message.cpp
  src/daemon/peer_connection.cpp
  src/daemon/p2p_manager.cpp
  src/daemon/node_identity.cpp        # NAT traversal Phase 1A: dineroid handshake keypair
  src/daemon/header_serialization.cpp
  src/network/utreexo_messages.cpp
  src/network/stateless_node.cpp

  # P2P infrastructure
  src/p2p/orphan_block_pool.cpp
  src/p2p/block_presence.cpp
)
