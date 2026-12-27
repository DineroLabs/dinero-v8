# Phase E.3: Integration & Testing
# Wallet Lifecycle + Fee Estimation + Transaction Assembly + Security Regression

message(STATUS "Configuring Phase E.3 integration tests...")

# Test 1: Wallet Lifecycle (E.3.1)
# NOTE: Disabled - requires ENABLE_LIGHTNING for LightningService symbols
# TODO: Re-enable when lightning module is fully integrated
# add_executable(test_wallet_lifecycle_e3
#     test_wallet_lifecycle_e3.cpp
# )
#
# target_link_libraries(test_wallet_lifecycle_e3 PRIVATE
#     dinero_consensus
#     dinero_chainstate
#     dinero_wallet
#     dinero_crypto
#     lightning_core_static
#     bulletproofs_ffi
#     ${ROCKSDB_LIBRARY}
#     secp256k1
#     sqlite3
#     argon2
#     jsoncpp_static
#     GTest::gtest
# )
#
# target_include_directories(test_wallet_lifecycle_e3 PRIVATE
#     ${CMAKE_SOURCE_DIR}/include
#     ${CMAKE_SOURCE_DIR}/src
#     ${CMAKE_BINARY_DIR}
#     ${CMAKE_CURRENT_SOURCE_DIR}
#     ${CMAKE_SOURCE_DIR}/third_party/rocksdb/include
#     ${CMAKE_SOURCE_DIR}/third_party/jsoncpp/include
#     ${CMAKE_SOURCE_DIR}/third_party/argon2/include
# )
#
# target_compile_definitions(test_wallet_lifecycle_e3 PRIVATE
#     CMAKE_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
# )
#
# # Add Apple frameworks if on macOS
# if(APPLE)
#     target_link_libraries(test_wallet_lifecycle_e3 PRIVATE
#         "-framework Security"
#         "-framework CoreFoundation"
#     )
# endif()
#
# # Register test with CTest
# add_test(NAME WalletLifecycleE3 COMMAND test_wallet_lifecycle_e3)

# ═══════════════════════════════════════════════════════════════════════
# Phase F.5: End-to-End Mining Policy Integration Tests
# ═══════════════════════════════════════════════════════════════════════

message(STATUS "Configuring Phase F.5 end-to-end tests...")

# E2E Test Harness Library (requires curl)
if(NOT TARGET CURL::libcurl)
  find_package(CURL QUIET)
endif()
if(CURL_FOUND)
    add_library(e2e_test_harness STATIC
        e2e_test_harness.cpp
    )

    target_link_libraries(e2e_test_harness PUBLIC
        jsoncpp_static
        CURL::libcurl
    )

    target_include_directories(e2e_test_harness PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/third_party/jsoncpp/include
    )
else()
    message(STATUS "  ⊘ E2E test harness skipped (libcurl not found)")
endif()

# Mining Policy E2E Tests (requires curl for e2e_test_harness)
if(CURL_FOUND AND EXISTS ${CMAKE_SOURCE_DIR}/tests/integration/test_mining_policy_e2e.cpp)
    add_executable(test_mining_policy_e2e
        test_mining_policy_e2e.cpp
    )

    target_link_libraries(test_mining_policy_e2e PRIVATE
        e2e_test_harness
        jsoncpp_static
        CURL::libcurl
        GTest::gtest
    )

    target_include_directories(test_mining_policy_e2e PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/third_party/jsoncpp/include
    )

    # Registration is UNCONDITIONAL (issue #428). The previous gate was a
    # configure-time find_program(DINEROD_BINARY dinerod PATHS <src> <build>),
    # which on a clean checkout always fails — configure runs before build, so
    # ${CMAKE_BINARY_DIR}/dinerod does not exist yet. CI therefore never
    # REGISTERED this test or ColdStartConsensus: they did not fail, they
    # silently did not exist, which is how #413 survived for months. It also
    # made coverage build-order dependent: the tests appeared only if some
    # dinerod happened to be findable when cmake last ran.
    #
    # dinerod is an in-tree target, so its path is known at configure time
    # regardless of build order. Depend on the target and hand the harness the
    # absolute path via the DINEROD environment variable — no PATH lookup, no
    # reliance on the process working directory.
    add_dependencies(test_mining_policy_e2e dinerod)
    add_test(NAME MiningPolicyE2E COMMAND test_mining_policy_e2e)
    set_tests_properties(MiningPolicyE2E PROPERTIES
        LABELS "e2e;mining;policy;f5;e2e-daemon"
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        TIMEOUT 120
    )
    message(STATUS "  ✓ MiningPolicyE2E registered (daemon: $<TARGET_FILE:dinerod>)")
endif()

# Shared RPC authcookie resolution regression for WebSocket/HTTP auth.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_ws_cookie_path_resolution.cpp)
    add_executable(test_ws_cookie_path_resolution
        test_ws_cookie_path_resolution.cpp
        ${CMAKE_SOURCE_DIR}/src/daemon/auth_cookie.cpp
        ${CMAKE_SOURCE_DIR}/src/daemon/rpc_authcookie.cpp
        ${CMAKE_SOURCE_DIR}/src/common/logger.cpp
    )

    target_include_directories(test_ws_cookie_path_resolution PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/src
    )

    add_test(NAME WsCookiePathResolution COMMAND test_ws_cookie_path_resolution)
    set_tests_properties(WsCookiePathResolution PROPERTIES
        LABELS "rpc-smoke;rpc;websocket;auth"
        TIMEOUT 30
    )
    message(STATUS "  ✓ WsCookiePathResolution registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_parallel_block_download_targeted.sh)
    add_test(
        NAME ParallelBlockDownloadTargeted
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_parallel_block_download_targeted.sh
    )
    set_tests_properties(ParallelBlockDownloadTargeted PROPERTIES
        LABELS "integration;p2p;block-download"
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        TIMEOUT 180
    )
    message(STATUS "  ✓ ParallelBlockDownloadTargeted registered (daemon: $<TARGET_FILE:dinerod>)")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_lagging_peer_catchup_no_orphans.sh)
    add_test(
        NAME LaggingPeerCatchupNoOrphans
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_lagging_peer_catchup_no_orphans.sh
    )
    set_tests_properties(LaggingPeerCatchupNoOrphans PROPERTIES
        LABELS "integration;p2p;catchup;orphan"
        TIMEOUT 240
    )
    message(STATUS "  ✓ LaggingPeerCatchupNoOrphans registered")
endif()

# Live-path reachability test for #490: does BlockValidator's
# ConnectBlock/DisconnectBlock share the unchecked-remove defect found in the
# test-only ConsensusUTXOSet API? Cannot be answered by unit test -- ConnectBlock
# transitively pulls chainstate, wallet, vault, RPC and mempool -- so it runs
# against a real dinerod.
# Runtime enforcement of the fail-closed snapshot container-format policy.
# The unit tests prove the predicate; this proves LoadSnapshot() consults it,
# rejects with the exact policy error (not a checksum/truncation/base-block
# error), and mutates nothing -- including across a restart.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_snapshot_format_policy_runtime.sh)
    add_test(
        NAME SnapshotFormatPolicyRuntime
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_snapshot_format_policy_runtime.sh
    )
    set_tests_properties(SnapshotFormatPolicyRuntime PROPERTIES
        LABELS "integration;assumeutxo;snapshot;policy"
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        TIMEOUT 600
    )
    message(STATUS "  ✓ SnapshotFormatPolicyRuntime registered (daemon: $<TARGET_FILE:dinerod>)")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_utreexo_reorg_state_restoration.sh)
    add_test(
        NAME UtreexoLiveReorgStateRestoration
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_utreexo_reorg_state_restoration.sh
    )
    set_tests_properties(UtreexoLiveReorgStateRestoration PROPERTIES
        LABELS "integration;utreexo;reorg;restart;consensus"
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        TIMEOUT 900
    )
    message(STATUS "  ✓ UtreexoLiveReorgStateRestoration registered (daemon: $<TARGET_FILE:dinerod>)")
endif()

if(TARGET utreexo_retention_copy)
    add_test(
        NAME CheckpointRetentionDaemon
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_checkpoint_retention_daemon.sh
    )
    set_tests_properties(CheckpointRetentionDaemon PROPERTIES
        LABELS "integration;utreexo;retention;bridge;csn;reorg;restart"
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>;RETENTION_COPY=$<TARGET_FILE:utreexo_retention_copy>;MUTATOR=$<TARGET_FILE:utreexo_checkpoint_mutator>"
        TIMEOUT 900
        RUN_SERIAL TRUE
    )
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_reorg_event_feed.sh)
    add_test(
        NAME ReorgEventFeed
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_reorg_event_feed.sh
    )
    set_tests_properties(ReorgEventFeed PROPERTIES
        LABELS "integration;reorg;rpc;observability"
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        TIMEOUT 300
    )
    message(STATUS "  ✓ ReorgEventFeed registered (daemon: $<TARGET_FILE:dinerod>)")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_cross_seed_restart_reorg_parity.sh)
    add_test(
        NAME CrossSeedRestartReorgParity
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_cross_seed_restart_reorg_parity.sh
    )
    set_tests_properties(CrossSeedRestartReorgParity PROPERTIES
        LABELS "integration;p2p;reorg;restart;parity"
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        TIMEOUT 240
    )
    message(STATUS "  ✓ CrossSeedRestartReorgParity registered (daemon: $<TARGET_FILE:dinerod>)")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_cross_seed_teardown_lifecycle.sh)
    add_test(
        NAME CrossSeedTeardownLifecycle
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_cross_seed_teardown_lifecycle.sh
    )
    set_tests_properties(CrossSeedTeardownLifecycle PROPERTIES
        # This fast shell regression starts synthetic writers, not dinerod.
        # Keep it out of the excluded `integration` label so normal CI really
        # executes it rather than merely registering it.
        LABELS "p2p;cleanup;regression"
        TIMEOUT 30
    )
    message(STATUS "  ✓ CrossSeedTeardownLifecycle registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_connecttip_restart_equivalence.sh)
    add_test(
        NAME ConnectTipRestartEquivalence
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_connecttip_restart_equivalence.sh
    )
    set_tests_properties(ConnectTipRestartEquivalence PROPERTIES
        LABELS "integration;restart;chainstate;canonicality;phase1-canonical-recovery"
        TIMEOUT 420
    )
    message(STATUS "  ✓ ConnectTipRestartEquivalence registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_d3_full_user_tx_missing_undo.sh)
    add_test(
        NAME D3FullUserTxMissingUndo
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_d3_full_user_tx_missing_undo.sh
    )
    set_tests_properties(D3FullUserTxMissingUndo PROPERTIES
        LABELS "integration;restart;chainstate;reorg;undo;phase1-canonical-recovery"
        TIMEOUT 360
    )
    message(STATUS "  ✓ D3FullUserTxMissingUndo registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_undo_metadata_restamp.sh)
    add_test(
        NAME UndoMetadataRestamp
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_undo_metadata_restamp.sh
    )
    set_tests_properties(UndoMetadataRestamp PROPERTIES
        LABELS "integration;restart;chainstate;undo;metadata;phase1-canonical-recovery"
        TIMEOUT 300
    )
    message(STATUS "  ✓ UndoMetadataRestamp registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_reindex_chainstate_utreexo_equivalence.sh)
    add_test(
        NAME ReindexChainstateUtreexoEquivalence
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_reindex_chainstate_utreexo_equivalence.sh
    )
    set_tests_properties(ReindexChainstateUtreexoEquivalence PROPERTIES
        LABELS "integration;reindex;chainstate;utreexo;canonicality;phase1-canonical-recovery"
        TIMEOUT 300
    )
    message(STATUS "  ✓ ReindexChainstateUtreexoEquivalence registered")
endif()

# A foreground maintenance reindex must run once and fail closed even when
# the datadir is new and its block archive is empty.
add_test(
    NAME ReindexSingleInvocation
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_reindex_single_invocation.sh
)
set_tests_properties(ReindexSingleInvocation PROPERTIES
    ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
    LABELS "integration;reindex;startup;maintenance"
    TIMEOUT 60
)

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_reindex_promotion_restart_equivalence.sh)
    add_test(
        NAME ReindexPromotionRestartEquivalence
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_reindex_promotion_restart_equivalence.sh
    )
    set_tests_properties(ReindexPromotionRestartEquivalence PROPERTIES
        LABELS "integration;restart;reindex;canonicality;phase1-canonical-recovery"
        TIMEOUT 480
    )
    message(STATUS "  ✓ ReindexPromotionRestartEquivalence registered")
endif()

# Finding 13 / finding 2 end-to-end: a forged base+1 Utreexo root must be
# rejected AT ACCEPT TIME and never stored. SKIP_RETURN_CODE 77 so an inability
# to construct the forged block reports as skipped, never as a silent pass.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_deferred_base_child_forged_root.sh)
    add_test(
        NAME DeferredBaseChildForgedRoot
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_deferred_base_child_forged_root.sh
    )
    set_tests_properties(DeferredBaseChildForgedRoot PROPERTIES
        LABELS "integration;assumeutxo;utreexo;canonicality;e2e"
        TIMEOUT 900
        SKIP_RETURN_CODE 77
    )
    message(STATUS "  ✓ DeferredBaseChildForgedRoot registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_invalidity_restart_sticky.sh)
    add_test(
        NAME InvalidityRestartSticky
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_invalidity_restart_sticky.sh
    )
    set_tests_properties(InvalidityRestartSticky PROPERTIES
        LABELS "integration;restart;invalidity;canonicality;phase1-canonical-recovery"
        TIMEOUT 240
    )
    message(STATUS "  ✓ InvalidityRestartSticky registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_invalidity_crash_restart_equivalence.sh)
    add_test(
        NAME InvalidityCrashRestartEquivalence
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_invalidity_crash_restart_equivalence.sh
    )
    set_tests_properties(InvalidityCrashRestartEquivalence PROPERTIES
        LABELS "integration;restart;invalidity;canonicality;phase1-canonical-recovery"
        TIMEOUT 240
    )
    message(STATUS "  ✓ InvalidityCrashRestartEquivalence registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_reconsider_crash_restart_equivalence.sh)
    add_test(
        NAME ReconsiderCrashRestartEquivalence
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_reconsider_crash_restart_equivalence.sh
    )
    set_tests_properties(ReconsiderCrashRestartEquivalence PROPERTIES
        LABELS "integration;restart;invalidity;canonicality;phase1-canonical-recovery"
        TIMEOUT 360
    )
    message(STATUS "  ✓ ReconsiderCrashRestartEquivalence registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_invalidity_import_equivalence.sh)
    add_test(
        NAME InvalidityImportEquivalence
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_invalidity_import_equivalence.sh
    )
    set_tests_properties(InvalidityImportEquivalence PROPERTIES
        LABELS "integration;restart;invalidity;canonicality;phase1-canonical-recovery"
        TIMEOUT 240
    )
    message(STATUS "  ✓ InvalidityImportEquivalence registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_script_validity_durability.sh)
    add_test(
        NAME ScriptValidityDurability
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_script_validity_durability.sh
    )
    set_tests_properties(ScriptValidityDurability PROPERTIES
        LABELS "integration;restart;canonicality"
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        TIMEOUT 300
    )
    message(STATUS "  ✓ ScriptValidityDurability registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_script_validity_crash_ordering.sh)
    add_test(
        NAME ScriptValidityCrashOrdering
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_script_validity_crash_ordering.sh
    )
    set_tests_properties(ScriptValidityCrashOrdering PROPERTIES
        LABELS "integration;restart;canonicality"
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        TIMEOUT 300
    )
    message(STATUS "  ✓ ScriptValidityCrashOrdering registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_mine_after_invalidate.sh)
    add_test(
        NAME MineAfterInvalidate
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_mine_after_invalidate.sh
    )
    set_tests_properties(MineAfterInvalidate PROPERTIES
        LABELS "integration;restart;canonicality"
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        TIMEOUT 300
    )
    message(STATUS "  ✓ MineAfterInvalidate registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_mine_after_invalidate_restart.sh)
    add_test(
        NAME MineAfterInvalidateRestart
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_mine_after_invalidate_restart.sh
    )
    set_tests_properties(MineAfterInvalidateRestart PROPERTIES
        LABELS "integration;restart;canonicality"
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        TIMEOUT 420
    )
    message(STATUS "  ✓ MineAfterInvalidateRestart registered")
    if(DINERO_SHIELDED_REGTEST_FORK)
        # Same check on the Orchard builder: this regtest activates at h102.
        add_test(
            NAME MineAfterInvalidateRestartOrchard
            COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_mine_after_invalidate_restart.sh
        )
        set_tests_properties(MineAfterInvalidateRestartOrchard PROPERTIES
            LABELS "integration;restart;canonicality"
            ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>;SEED_BLOCKS=110"
            TIMEOUT 420
        )
    endif()
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_fork_block_status_restart.sh)
    add_test(
        NAME ForkBlockStatusRestart
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_fork_block_status_restart.sh
    )
    set_tests_properties(ForkBlockStatusRestart PROPERTIES
        LABELS "integration;restart;canonicality"
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        TIMEOUT 300
    )
    message(STATUS "  ✓ ForkBlockStatusRestart registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_script_validity_reorg.sh)
    add_test(
        NAME ScriptValidityReorg
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_script_validity_reorg.sh
    )
    set_tests_properties(ScriptValidityReorg PROPERTIES
        LABELS "integration;restart;canonicality"
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        TIMEOUT 300
    )
    message(STATUS "  ✓ ScriptValidityReorg registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_rpc_error_envelope.sh)
    add_test(
        NAME RpcErrorEnvelope
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_rpc_error_envelope.sh
    )
    set_tests_properties(RpcErrorEnvelope PROPERTIES
        LABELS "integration;canonicality"
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        TIMEOUT 300
    )
    message(STATUS "  ✓ RpcErrorEnvelope registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_tip_persist_restart_equivalence.sh)
    add_test(
        NAME TipPersistRestartEquivalence
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_tip_persist_restart_equivalence.sh
    )
    set_tests_properties(TipPersistRestartEquivalence PROPERTIES
        LABELS "integration;restart;chainstate;utreexo;canonicality;phase1-canonical-recovery"
        TIMEOUT 240
    )
    message(STATUS "  ✓ TipPersistRestartEquivalence registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_recovery_marker_restart_equivalence.sh)
    add_test(
        NAME RecoveryMarkerRestartEquivalence
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_recovery_marker_restart_equivalence.sh
    )
    set_tests_properties(RecoveryMarkerRestartEquivalence PROPERTIES
        LABELS "integration;restart;recovery-marker;canonicality;phase1-canonical-recovery"
        TIMEOUT 240
    )
    message(STATUS "  ✓ RecoveryMarkerRestartEquivalence registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_reorg_marker_aligned_restart_equivalence.sh)
    add_test(
        NAME ReorgMarkerAlignedRestartEquivalence
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_reorg_marker_aligned_restart_equivalence.sh
    )
    set_tests_properties(ReorgMarkerAlignedRestartEquivalence PROPERTIES
        LABELS "integration;restart;recovery-marker;canonicality;phase1-canonical-recovery"
        TIMEOUT 240
    )
    message(STATUS "  ✓ ReorgMarkerAlignedRestartEquivalence registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_interrupted_reorg_fail_safe.sh)
    add_test(
        NAME InterruptedReorgFailSafe
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_interrupted_reorg_fail_safe.sh
    )
    set_tests_properties(InterruptedReorgFailSafe PROPERTIES
        LABELS "integration;restart;recovery-marker;canonicality;phase1-canonical-recovery"
        TIMEOUT 180
    )
    message(STATUS "  ✓ InterruptedReorgFailSafe registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_header_cf_restart_equivalence.sh)
    add_test(
        NAME HeaderCFRestartEquivalence
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_header_cf_restart_equivalence.sh
    )
    set_tests_properties(HeaderCFRestartEquivalence PROPERTIES
        LABELS "integration;restart;headers;canonicality;phase1-canonical-recovery"
        TIMEOUT 240
    )
    message(STATUS "  ✓ HeaderCFRestartEquivalence registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_header_filter_replay_equivalence.sh)
    add_test(
        NAME HeaderFilterReplayEquivalence
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_header_filter_replay_equivalence.sh
    )
    set_tests_properties(HeaderFilterReplayEquivalence PROPERTIES
        LABELS "integration;replay;headers;filters;canonicality;phase1-canonical-recovery"
        TIMEOUT 300
    )
    message(STATUS "  ✓ HeaderFilterReplayEquivalence registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_position_index_restart_equivalence.sh)
    add_test(
        NAME PositionIndexRestartEquivalence
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_position_index_restart_equivalence.sh
    )
    set_tests_properties(PositionIndexRestartEquivalence PROPERTIES
        LABELS "integration;restart;utreexo;position-index;canonicality;phase1-canonical-recovery"
        TIMEOUT 240
    )
    message(STATUS "  ✓ PositionIndexRestartEquivalence registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_header_backlog_restart_equivalence.sh)
    add_test(
        NAME HeaderBacklogRestartEquivalence
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_header_backlog_restart_equivalence.sh
    )
    set_tests_properties(HeaderBacklogRestartEquivalence PROPERTIES
        LABELS "integration;restart;headers;checkpoint;canonicality;phase1-canonical-recovery"
        ENVIRONMENT "DINERO_BUILD_DIR=${CMAKE_BINARY_DIR}"
        TIMEOUT 240
    )
    message(STATUS "  ✓ HeaderBacklogRestartEquivalence registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_compact_block_relay_e2e.sh)
    add_test(
        NAME CompactBlockRelayE2E
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_compact_block_relay_e2e.sh
    )
    set_tests_properties(CompactBlockRelayE2E PROPERTIES
        LABELS "integration;p2p;compact-blocks"
        TIMEOUT 240
    )
    message(STATUS "  ✓ CompactBlockRelayE2E registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_peer_metadata_runtime_identity.sh)
    add_test(
        NAME PeerMetadataRuntimeIdentity
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_peer_metadata_runtime_identity.sh
    )
    set_tests_properties(PeerMetadataRuntimeIdentity PROPERTIES
        LABELS "integration;p2p;peer-metadata"
        TIMEOUT 180
    )
    message(STATUS "  ✓ PeerMetadataRuntimeIdentity registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_chain_identity_sync.sh)
    add_test(
        NAME ChainIdentitySync
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_chain_identity_sync.sh
    )
    set_tests_properties(ChainIdentitySync PROPERTIES
        LABELS "chain-identity-smoke;consensus;chain-identity"
        TIMEOUT 30
    )
    message(STATUS "  ✓ ChainIdentitySync registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_testnet_cold_start_genesis.sh)
    add_test(
        NAME TestnetColdStartGenesis
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_testnet_cold_start_genesis.sh
    )
    set_tests_properties(TestnetColdStartGenesis PROPERTIES
        LABELS "chain-identity-smoke;consensus;chain-identity;testnet"
        TIMEOUT 120
    )
    message(STATUS "  ✓ TestnetColdStartGenesis registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_p2pservice_network_control.sh)
    add_test(
        NAME P2PServiceNetworkControl
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_p2pservice_network_control.sh
    )
    set_tests_properties(P2PServiceNetworkControl PROPERTIES
        LABELS "p2p-network-control-smoke;p2p;rpc;network-control"
        TIMEOUT 180
    )
    message(STATUS "  ✓ P2PServiceNetworkControl registered")
endif()

# AssumeUTXO replay engine keystone e2e (plan 2026-06-10 Task 8):
# real genesis->base replay retires the trust marker (spec Required Test 4),
# poisoned snapshot goes fatal_mismatch and survives restart (Required Test 1),
# operator reset recovers, different-base re-entry refused, and a persisted
# stall recovers across restarts through the real worker.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_assumeutxo_replay_e2e.sh)
    add_test(
        NAME AssumeUtxoReplayE2E
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=${PRE_ORCHARD_DINEROD}"
            bash ${CMAKE_CURRENT_SOURCE_DIR}/test_assumeutxo_replay_e2e.sh
    )
    # NOTE: deliberately NOT labeled "integration" — the CI ctest lane runs
    # --label-exclude 'integration|...', so that label would silently drop the
    # keystone replay e2e from CI (same trap documented for P2PStalenessRecovery
    # below). This test gates spec Required Tests 1+4 end-to-end.
    set_tests_properties(AssumeUtxoReplayE2E PROPERTIES
        LABELS "assumeutxo;replay;e2e"
        TIMEOUT 600
    )
    message(STATUS "  ✓ AssumeUtxoReplayE2E registered")
endif()

# The source can legitimately fall back to another P2P port when its requested
# port is occupied. Exercise actual peer discovery and replay under that fault,
# in addition to the full unmodified A/D/B/C/F lifecycle above.
add_test(
    NAME AssumeUtxoReplayPortFallback
    COMMAND ${CMAKE_COMMAND} -E env
        "DINEROD=${PRE_ORCHARD_DINEROD}"
        python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_assumeutxo_replay_port_fallback.py
)
set_tests_properties(AssumeUtxoReplayPortFallback PROPERTIES
    LABELS "assumeutxo;replay;e2e"
    TIMEOUT 600
)

# issue #353 bug 2: AssumeUTXO promotion race. Source keeps mining PAST base and
# stays connected; the consumer's slowed genesis->base replay
# (DINERO_DEBUG_BG_VALIDATION_DELAY_MS) lets forward sync race the tip past base.
# Asserts the fix's hold line fires, promotion still writes the pre-base coin to
# the coin CF (gettxout non-null — the thing the bug breaks), catch-up to base+K,
# and clean mode exit. Neuter-proven (remove the ActivateBestChain cap -> A2 null).
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_assumeutxo_promotion_race.sh)
    add_test(
        NAME AssumeUtxoPromotionRace
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=${PRE_ORCHARD_DINEROD}"
            bash ${CMAKE_CURRENT_SOURCE_DIR}/test_assumeutxo_promotion_race.sh
    )
    # Deliberately NOT labeled "integration" — the CI ctest lane runs
    # --label-exclude 'integration|...', which would silently drop this from CI
    # (same trap documented for AssumeUtxoReplayE2E above).
    set_tests_properties(AssumeUtxoPromotionRace PROPERTIES
        LABELS "assumeutxo;replay;e2e;promotion-race"
        TIMEOUT 900
    )
    message(STATUS "  ✓ AssumeUtxoPromotionRace registered")
endif()

# Mobile-profile contract: assumeutxo_forward_connect=1 connects forward from
# the snapshot base immediately (no #361 hold), and promotion lands in
# advanced-tip mode (coin CF reconciled against the LIVE set, completion via
# durable marker, tip never regressed). Same topology + race lever as
# AssumeUtxoPromotionRace; asserts the forward-connect contract instead.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_assumeutxo_forward_connect.sh)
    add_test(
        NAME AssumeUtxoForwardConnect
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=${PRE_ORCHARD_DINEROD}"
            bash ${CMAKE_CURRENT_SOURCE_DIR}/test_assumeutxo_forward_connect.sh
    )
    # NOT labeled "integration" — same CI label-exclude trap as above.
    set_tests_properties(AssumeUtxoForwardConnect PROPERTIES
        LABELS "assumeutxo;replay;e2e;forward-connect"
        TIMEOUT 900
    )
    message(STATUS "  ✓ AssumeUtxoForwardConnect registered")

    add_test(
        NAME AssumeUtxoCorruptCheckpointRecovery
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=${PRE_ORCHARD_DINEROD}"
            "MUTATOR=$<TARGET_FILE:utreexo_checkpoint_mutator>"
            "CORRUPTION_RECOVERY_MODE=1"
            "BASE_HEIGHT=120"
            "POST_BASE_K=5"
            "BG_DELAY_MS=2000"
            "CHECKPOINT_INTERVAL=5"
            bash ${CMAKE_CURRENT_SOURCE_DIR}/test_assumeutxo_forward_connect.sh
    )
    set_tests_properties(AssumeUtxoCorruptCheckpointRecovery PROPERTIES
        LABELS "assumeutxo;replay;e2e;checkpoint-recovery"
        TIMEOUT 900
        RUN_SERIAL TRUE
    )
    message(STATUS "  ✓ AssumeUtxoCorruptCheckpointRecovery registered")

    # Incomplete-reorg startup recovery (assertion b): a snapshot node crashed
    # mid-reorg (reorg_in_progress marker + staled checkpoint) must AUTO-RECOVER
    # via clean re-bootstrap and RECONVERGE to the exact clean consensus state,
    # not abort. Reuses the corruption-recovery topology + adds the marker.
    add_test(
        NAME AssumeUtxoIncompleteReorgRecovery
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=${PRE_ORCHARD_DINEROD}"
            "MUTATOR=$<TARGET_FILE:utreexo_checkpoint_mutator>"
            "CORRUPTION_RECOVERY_MODE=1"
            "INCOMPLETE_REORG_MODE=1"
            "BASE_HEIGHT=120"
            "POST_BASE_K=5"
            "BG_DELAY_MS=2000"
            "CHECKPOINT_INTERVAL=5"
            bash ${CMAKE_CURRENT_SOURCE_DIR}/test_assumeutxo_forward_connect.sh
    )
    set_tests_properties(AssumeUtxoIncompleteReorgRecovery PROPERTIES
        LABELS "assumeutxo;replay;e2e;checkpoint-recovery;incomplete-reorg"
        TIMEOUT 900
        RUN_SERIAL TRUE
    )
    message(STATUS "  ✓ AssumeUtxoIncompleteReorgRecovery registered")

    # Block-90391 regression (STATELESS CSN undo path): a stateless consumer
    # forward-connects a post-base block that spends a PRE-BASE coin. That coin
    # is absent from the ordinary consumer ChainDB UTXO CF, so the CSN undo
    # reconstruction must recover it from the frozen pre-base store —
    # without the fix, ReconstructSpentCoinsFromChainDb aborts the connect and
    # the node stalls at base (the phone's 90391 brick). Asserts the fidelity
    # log (recovered height == known pre-base height AND coinbase == 1).
    add_test(
        NAME AssumeUtxoPrebaseSpendStatelessUndo
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=${PRE_ORCHARD_DINEROD}"
            "PREBASE_SPEND_MODE=1"
            "BASE_HEIGHT=120"
            "POST_BASE_K=5"
            "SRC_PREBASE_H=3"
            "BG_DELAY_MS=2000"
            "CHECKPOINT_INTERVAL=5"
            bash ${CMAKE_CURRENT_SOURCE_DIR}/test_assumeutxo_forward_connect.sh
    )
    set_tests_properties(AssumeUtxoPrebaseSpendStatelessUndo PROPERTIES
        LABELS "assumeutxo;replay;e2e;forward-connect;stateless-undo"
        TIMEOUT 900
        RUN_SERIAL TRUE
    )
    message(STATUS "  ✓ AssumeUtxoPrebaseSpendStatelessUndo registered")

    # Broadcast twin of the stateless undo regression. A live pre-base input
    # must resolve from the durable frozen store and pass the live-forest gate;
    # an input spent after the snapshot base must fail that same gate.
    # Runs while the harness's former fixed defaults (37200-37202, +100, +200)
    # are held busy, so a regression to fixed ports fails here every time.
    add_test(
        NAME AssumeUtxoPrebaseMempoolResolution
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=${PRE_ORCHARD_DINEROD}"
            "PREBASE_MEMPOOL_MODE=1"
            "BASE_HEIGHT=120"
            "SRC_PREBASE_H=3"
            "CHECKPOINT_INTERVAL=5"
            python3 ${CMAKE_CURRENT_SOURCE_DIR}/helpers/hold_ports.py
                37200 37201 37202 37300 37301 37302 37400 37401 37402 --
            bash ${CMAKE_CURRENT_SOURCE_DIR}/test_assumeutxo_forward_connect.sh
    )
    set_tests_properties(AssumeUtxoPrebaseMempoolResolution PROPERTIES
        LABELS "assumeutxo;replay;e2e;forward-connect;stateless-mempool"
        TIMEOUT 900
        RUN_SERIAL TRUE
    )
    message(STATUS "  ✓ AssumeUtxoPrebaseMempoolResolution registered")

    # Snapshot-rotation self-heal: a stateless node with a persisted ACTIVE
    # AssumeUTXO lifecycle pinned to a base whose snapshot has been ROTATED AWAY
    # (only a newer snapshot remains). Without the fix the node hard-fails to
    # start Chainstate ("no matching configured snapshot candidate") — a
    # reinstall-only brick. With the fix a node already bootstrapped past its
    # base CONTINUES on its own state: the missing snapshot file is moot, the
    # lifecycle/metadata/forest/shielded-marker are kept fully intact, the
    # different-base rehydrate is skipped, and it never adopts the newer base —
    # NO wipe, NO base swap. Asserts continue fired + own base kept (not the
    # newer one) + not-fatal/no-safe-mode + idempotent (no wipe across a double
    # restart).
    add_test(
        NAME AssumeUtxoSnapshotRotationSelfHeal
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=${PRE_ORCHARD_DINEROD}"
            "SNAPSHOT_ROTATION_SELFHEAL_MODE=1"
            "SELFHEAL_H_GONE=40"
            "SELFHEAL_H_NEW=80"
            "CHECKPOINT_INTERVAL=5"
            bash ${CMAKE_CURRENT_SOURCE_DIR}/test_assumeutxo_forward_connect.sh
    )
    set_tests_properties(AssumeUtxoSnapshotRotationSelfHeal PROPERTIES
        LABELS "assumeutxo;replay;e2e;self-heal;snapshot-rotation"
        TIMEOUT 900
        RUN_SERIAL TRUE
    )
    message(STATUS "  ✓ AssumeUtxoSnapshotRotationSelfHeal registered")

endif()

# #353 late-import continuation: the snapshot is active before the funded
# mnemonic is imported. Missing selected history must defer without publishing
# partial coins. The explicit authenticated recovery RPC restores the inventory
# after creation bodies are fetched over loopback P2P, without another import.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_assumeutxo_late_wallet_import.sh)
    add_test(
        NAME AssumeUtxoLateWalletImport
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=${PRE_ORCHARD_DINEROD}"
            bash ${CMAKE_CURRENT_SOURCE_DIR}/test_assumeutxo_late_wallet_import.sh
    )
    # The broad CI lane excludes integration tests, so tests.yml invokes this
    # exact name serially with --no-tests=error.  Keeping the label honest also
    # prevents a second expensive daemon run in the broad lane.
    set_tests_properties(AssumeUtxoLateWalletImport PROPERTIES
        LABELS "integration;assumeutxo;snapshot;wallet;recovery"
        TIMEOUT 600
        RUN_SERIAL TRUE
    )
    message(STATUS "  ✓ AssumeUtxoLateWalletImport registered")
endif()

# issue #214: two-node integration repro of in-daemon staleness recovery.
# CONTROL (recovery off -> stays stuck) vs EXPERIMENT (recovery on -> re-getheaders
# and catches up). Needs the DINERO_TEST_* regtest hooks built into dinerod.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_p2p_staleness_recovery.sh)
    add_test(
        NAME P2PStalenessRecovery
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_p2p_staleness_recovery.sh
    )
    # NOTE: deliberately NOT labeled "integration" — the CI ctest lane runs
    # --label-exclude 'integration|...', so that label would silently drop this
    # test from CI. Mirror P2PServiceNetworkControl's label set, which DOES run.
    set_tests_properties(P2PStalenessRecovery PROPERTIES
        LABELS "p2p-network-control-smoke;p2p;staleness-recovery;network-control"
        TIMEOUT 240
    )
    message(STATUS "  ✓ P2PStalenessRecovery (#214) registered")
endif()

if(UNIX AND DINERO_ENABLE_QUIC AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_direct_quic_sync.sh)
    find_program(DINERO_BASH_EXECUTABLE bash)
    if(DINERO_BASH_EXECUTABLE)
        add_test(
            NAME DirectQuicSync
            COMMAND ${CMAKE_COMMAND} -E env
                "DINEROD=$<TARGET_FILE:dinerod>"
                ${DINERO_BASH_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test_direct_quic_sync.sh
        )
        set_tests_properties(DirectQuicSync PROPERTIES
            LABELS "integration;p2p;quic"
            TIMEOUT 300
        )
    endif()
endif()

if(UNIX AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_p2p_connection_limit.sh)
    find_program(DINERO_BASH_EXECUTABLE bash)
    if(DINERO_BASH_EXECUTABLE)
        add_test(
            NAME P2PConnectionLimitIntegration
            COMMAND ${CMAKE_COMMAND} -E env
                "DINEROD=$<TARGET_FILE:dinerod>"
                ${DINERO_BASH_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test_p2p_connection_limit.sh
        )
        set_tests_properties(P2PConnectionLimitIntegration PROPERTIES
            LABELS "p2p;network-control"
            TIMEOUT 120
            RUN_SERIAL TRUE
        )
    endif()
endif()

if(UNIX AND NOT APPLE AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_relay_nat_netns.sh)
    find_program(DINERO_BASH_EXECUTABLE bash)
    if(DINERO_BASH_EXECUTABLE)
        add_test(
            NAME RelayNatNetnsHarness
            COMMAND ${CMAKE_COMMAND} -E env
                "DINEROD=$<TARGET_FILE:dinerod>"
                ${DINERO_BASH_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test_relay_nat_netns.sh
        )
        set_tests_properties(RelayNatNetnsHarness PROPERTIES
            LABELS "integration;p2p;relay;nat;netns"
            TIMEOUT 300
            SKIP_RETURN_CODE 77
        )
        message(STATUS "  ✓ RelayNatNetnsHarness registered (set DINERO_RUN_NETNS_NAT=1 and run as root)")
    else()
        message(STATUS "  ⊘ RelayNatNetnsHarness skipped (bash not found)")
    endif()
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_rpc_stop_clean_shutdown.sh)
    add_test(
        NAME RpcStopCleanShutdown
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_rpc_stop_clean_shutdown.sh
    )
    set_tests_properties(RpcStopCleanShutdown PROPERTIES
        LABELS "rpc-shutdown-smoke;rpc;shutdown"
        TIMEOUT 120
    )
    message(STATUS "  ✓ RpcStopCleanShutdown registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_dpi_header_filter_proof_flow.sh)
    add_test(
        NAME DpiHeaderFilterProofFlow
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            "DPI_ARTIFACT_DIR=${CMAKE_BINARY_DIR}/Testing/dpi-header-filter-proof-flow"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_dpi_header_filter_proof_flow.sh
    )
    set_tests_properties(DpiHeaderFilterProofFlow PROPERTIES
        LABELS "dpi-light-wallet-smoke;wallet;utreexo;dpi;filters"
        TIMEOUT 240
    )
    message(STATUS "  ✓ DpiHeaderFilterProofFlow registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_address_balance_mempool_overlay.sh)
    add_test(
        NAME AddressBalanceMempoolOverlay
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_address_balance_mempool_overlay.sh
    )
    set_tests_properties(AddressBalanceMempoolOverlay PROPERTIES
        LABELS "mempool-rawtx-smoke;rpc;mempool;wallet;address-index"
        TIMEOUT 180
    )
    message(STATUS "  ✓ AddressBalanceMempoolOverlay registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_address_index_cross_hrp.sh)
    add_test(
        NAME AddressIndexCrossHRP
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_address_index_cross_hrp.sh
    )
    set_tests_properties(AddressIndexCrossHRP PROPERTIES
        LABELS "rpc-smoke;rpc;wallet;address-index;bech32"
        TIMEOUT 180
    )
    message(STATUS "  ✓ AddressIndexCrossHRP registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_p2mr_address_index_rpc_smoke.sh)
    add_test(
        NAME P2MRAddressIndexRpcSmoke
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_p2mr_address_index_rpc_smoke.sh
    )
    set_tests_properties(P2MRAddressIndexRpcSmoke PROPERTIES
        LABELS "p2mr-address-smoke;rpc;wallet;address-index;p2mr"
        TIMEOUT 240
    )
    message(STATUS "  ✓ P2MRAddressIndexRpcSmoke registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_address_parent_child_mempool_lifecycle.sh)
    add_test(
        NAME AddressParentChildMempoolLifecycle
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_address_parent_child_mempool_lifecycle.sh
    )
    set_tests_properties(AddressParentChildMempoolLifecycle PROPERTIES
        LABELS "mempool-package-smoke;rpc;mempool;wallet;address-index;parent-child"
        TIMEOUT 180
    )
    message(STATUS "  ✓ AddressParentChildMempoolLifecycle registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_taproot_signrawtransaction_rbf_overlay.sh)
    add_test(
        NAME TaprootSignRawTransactionRbfOverlay
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_taproot_signrawtransaction_rbf_overlay.sh
    )
    set_tests_properties(TaprootSignRawTransactionRbfOverlay PROPERTIES
        LABELS "mempool-rawtx-smoke;wallet;mempool;rbf;taproot"
        TIMEOUT 240
    )
    message(STATUS "  ✓ TaprootSignRawTransactionRbfOverlay registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_taproot_signrawtransaction_rbf_confirmation.sh)
    add_test(
        NAME TaprootSignRawTransactionRbfConfirmation
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_taproot_signrawtransaction_rbf_confirmation.sh
    )
    set_tests_properties(TaprootSignRawTransactionRbfConfirmation PROPERTIES
        LABELS "mempool-rawtx-smoke;wallet;mempool;rbf;taproot"
        TIMEOUT 240
    )
    message(STATUS "  ✓ TaprootSignRawTransactionRbfConfirmation registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_parent_child_rbf_replacement_with_mempool_parent.sh)
    add_test(
        NAME ParentChildRbfReplacementWithMempoolParent
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_parent_child_rbf_replacement_with_mempool_parent.sh
    )
    set_tests_properties(ParentChildRbfReplacementWithMempoolParent PROPERTIES
        LABELS "mempool-package-smoke;wallet;mempool;rbf;parent-child"
        TIMEOUT 240
    )
    message(STATUS "  ✓ ParentChildRbfReplacementWithMempoolParent registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_wallet_createrawtransaction_scriptpubkey_outputs.sh)
    add_test(
        NAME WalletCreateRawTransactionScriptPubKeyOutputs
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_wallet_createrawtransaction_scriptpubkey_outputs.sh
    )
    set_tests_properties(WalletCreateRawTransactionScriptPubKeyOutputs PROPERTIES
        LABELS "mempool-rawtx-smoke;wallet;rawtx;taproot;scriptpubkey"
        TIMEOUT 180
    )
    message(STATUS "  ✓ WalletCreateRawTransactionScriptPubKeyOutputs registered")
endif()

add_test(
    NAME CovenantWalletMultinodeLifecycle
    COMMAND ${CMAKE_COMMAND} -E env
        "DINEROD=$<TARGET_FILE:dinerod>"
        ${CMAKE_CURRENT_SOURCE_DIR}/test_covenant_wallet_multinode_lifecycle.sh
)
set_tests_properties(CovenantWalletMultinodeLifecycle PROPERTIES
    LABELS "integration;covenant;wallet;rpc;multinode;relay;restart;reorg;regtest;serial"
    TIMEOUT 360
    RUN_SERIAL TRUE
)
message(STATUS "  ✓ CovenantWalletMultinodeLifecycle registered unconditionally")

add_test(
    NAME ContextualLocksLifecycle
    COMMAND ${CMAKE_COMMAND} -E env
        "DINEROD=${PRE_ORCHARD_DINEROD}" # ends with a regtest reindex
        ${CMAKE_CURRENT_SOURCE_DIR}/test_contextual_locks_lifecycle.sh
)
set_tests_properties(ContextualLocksLifecycle PROPERTIES
    LABELS "integration;covenant;wallet;rpc;multinode;relay;restart;reorg;regtest;serial"
    TIMEOUT 360
    RUN_SERIAL TRUE
)
message(STATUS "  ✓ ContextualLocksLifecycle registered unconditionally")

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_wallet_listunspent_excludes_mempool_spent.sh)
    add_test(
        NAME WalletListUnspentExcludesMempoolSpent
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_wallet_listunspent_excludes_mempool_spent.sh
    )
    set_tests_properties(WalletListUnspentExcludesMempoolSpent PROPERTIES
        LABELS "rpc-smoke;rpc;wallet;mempool;rawtx;listunspent"
        TIMEOUT 180
    )
    message(STATUS "  ✓ WalletListUnspentExcludesMempoolSpent registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_mempool_test_accept_read_only.sh)
    add_test(
        NAME MempoolTestAcceptReadOnly
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_mempool_test_accept_read_only.sh
    )
    set_tests_properties(MempoolTestAcceptReadOnly PROPERTIES
        LABELS "integration;rpc;mempool;read-only;regression"
        TIMEOUT 180
    )
    message(STATUS "  ✓ MempoolTestAcceptReadOnly registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_rbf_policy_reporting.sh)
    add_test(
        NAME RbfPolicyReporting
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_rbf_policy_reporting.sh
    )
    set_tests_properties(RbfPolicyReporting PROPERTIES
        LABELS "mempool-rawtx-smoke;rpc;mempool;rbf"
        TIMEOUT 120
    )
    message(STATUS "  ✓ RbfPolicyReporting registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_filter_commitment_activation_boundary.sh)
    add_test(
        NAME FilterCommitmentActivationBoundary
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_filter_commitment_activation_boundary.sh
    )
    set_tests_properties(FilterCommitmentActivationBoundary PROPERTIES
        LABELS "filter-commitment-smoke;mining;filters;activation;boundary"
        TIMEOUT 900
    )
    message(STATUS "  ✓ FilterCommitmentActivationBoundary registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_external_miner_coinbasetxn_filter_commitment.sh)
    add_test(
        NAME ExternalMinerCoinbaseTxnFilterCommitment
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_external_miner_coinbasetxn_filter_commitment.sh
    )
    set_tests_properties(ExternalMinerCoinbaseTxnFilterCommitment PROPERTIES
        LABELS "filter-commitment-smoke;mining;filters;external-miner;coinbase"
        TIMEOUT 1200
    )
    message(STATUS "  ✓ ExternalMinerCoinbaseTxnFilterCommitment registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_restart_churn_boringness.sh)
    add_test(
        NAME RestartChurnBoringnessGate
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=${PRE_ORCHARD_DINEROD}"
            PROFILE=gate
            ${CMAKE_CURRENT_SOURCE_DIR}/test_restart_churn_boringness.sh
    )
    set_tests_properties(RestartChurnBoringnessGate PROPERTIES
        LABELS "integration;soak;restart;churn"
        TIMEOUT 900
    )
    message(STATUS "  ✓ RestartChurnBoringnessGate registered")
endif()

# Issue #738: node on a minority tip never receives competing headers from a
# directly connected peer. Two-node regtest topologies (reconnect + live-link
# variants); fails while the defect is present.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_minority_tip_header_relay.sh)
    add_test(
        NAME MinorityTipHeaderRelay
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_minority_tip_header_relay.sh
    )
    set_tests_properties(MinorityTipHeaderRelay PROPERTIES
        LABELS "integration;p2p;reorg;header-sync"
        TIMEOUT 900
    )
    message(STATUS "  ✓ MinorityTipHeaderRelay registered")
endif()

# v8.2.4 first run from a snapshot: no wallet may be created or restored (and no
# implicit default wallet made) while the node is still loading its starting
# snapshot; a placeholder height would seal a birth below the snapshot base.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_snapshot_pending_wallet_guard.sh)
    add_test(
        NAME SnapshotPendingWalletGuard
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_snapshot_pending_wallet_guard.sh
    )
    set_tests_properties(SnapshotPendingWalletGuard PROPERTIES
        LABELS "integration;wallet;snapshot"
        TIMEOUT 300
    )
    message(STATUS "  ✓ SnapshotPendingWalletGuard registered")
endif()

# Issue #741: after a reorg, getchaintips must still list the abandoned branch
# (status valid-fork, branchlen = branch length) instead of only the active tip.
# Two-node regtest: A mines a 2-block side branch while partitioned, B mines a
# heavier branch, heal, A reorgs; assert A's getchaintips.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_getchaintips_valid_fork.sh)
    add_test(
        NAME GetChainTipsValidFork
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_getchaintips_valid_fork.sh
    )
    set_tests_properties(GetChainTipsValidFork PROPERTIES
        LABELS "integration;rpc;reorg"
        TIMEOUT 600
    )
    message(STATUS "  ✓ GetChainTipsValidFork registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_consensus_introspection_rpc.sh)
    add_test(
        NAME ConsensusIntrospectionRpc
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_consensus_introspection_rpc.sh
    )
    set_tests_properties(ConsensusIntrospectionRpc PROPERTIES
        LABELS "integration;rpc;consensus;observability"
        TIMEOUT 180
    )
    message(STATUS "  ✓ ConsensusIntrospectionRpc registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_bridge_csn_historical_spend_relay.sh)
    add_test(
        NAME BridgeCsnHistoricalSpendRelay
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_bridge_csn_historical_spend_relay.sh
    )
    set_tests_properties(BridgeCsnHistoricalSpendRelay PROPERTIES
        LABELS "integration;p2p;utreexo;bridge;csn;historical-spend"
        TIMEOUT 240
    )
    message(STATUS "  ✓ BridgeCsnHistoricalSpendRelay registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_bridge_assisted_spend_flow.sh)
    add_test(
        NAME CsnBridgeAssistedSpendFlow
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_bridge_assisted_spend_flow.sh
    )
    set_tests_properties(CsnBridgeAssistedSpendFlow PROPERTIES
        LABELS "integration;wallet;utreexo;bridge;csn;spend"
        TIMEOUT 300
    )
    message(STATUS "  ✓ CsnBridgeAssistedSpendFlow registered")
endif()

# Issue #538 — failure-diagnostic capture guard.  Pure shell, spawns no daemon,
# binds no port, finishes in well under a second.  Registered WITHOUT the
# 'integration' label on purpose: that label is excluded by the Tests workflow's
# main ctest lane, and an unlabeled fast test runs there without needing an
# exact-name carve-out that could later be dropped.
add_test(
    NAME FailureLogCapture
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_failure_log_capture.sh
)
set_tests_properties(FailureLogCapture PROPERTIES
    LABELS "diagnostics;reorg"
    TIMEOUT 60
)
message(STATUS "  ✓ FailureLogCapture registered")

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_spend_reorg_reconciliation.sh)
    add_test(
        NAME CsnSpendReorgReconciliation
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_spend_reorg_reconciliation.sh
    )
    set_tests_properties(CsnSpendReorgReconciliation PROPERTIES
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        LABELS "integration;wallet;utreexo;bridge;csn;reorg"
        TIMEOUT 600
        RUN_SERIAL TRUE
    )
    message(STATUS "  ✓ CsnSpendReorgReconciliation registered")
endif()
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_mining_rpc_contract.py)
    add_test(
        NAME CsnMiningRpcHarness
        COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_mining_rpc_contract.py
            ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_spend_reorg_reconciliation.sh
            ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_shielded_reorg_invertibility.sh
    )
    set_tests_properties(CsnMiningRpcHarness PROPERTIES
        LABELS "integration;csn;harness" TIMEOUT 10)
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/utreexo_checkpoint_mutator.cpp)
    add_executable(utreexo_checkpoint_mutator
        utreexo_checkpoint_mutator.cpp
        ${CMAKE_SOURCE_DIR}/src/storage/chain_db.cpp
        ${CMAKE_SOURCE_DIR}/src/primitives/block.cpp
        ${CMAKE_SOURCE_DIR}/src/primitives/transaction.cpp
        ${CMAKE_SOURCE_DIR}/src/primitives/transaction_serializer.cpp
        ${CMAKE_SOURCE_DIR}/src/primitives/uint256.cpp
        ${CMAKE_SOURCE_DIR}/src/consensus/undo.cpp
        ${CMAKE_SOURCE_DIR}/src/crypto/sha256.cpp
        ${CMAKE_SOURCE_DIR}/src/common/logger.cpp
        ${CMAKE_SOURCE_DIR}/src/common/json_logger.cpp
        ${CMAKE_SOURCE_DIR}/src/common/sha256d.cpp
        ${CMAKE_SOURCE_DIR}/src/consensus/chainwork.cpp
    )
    target_link_libraries(utreexo_checkpoint_mutator PRIVATE
        dinero_consensus
        dinero_crypto
        RocksDB::rocksdb
        jsoncpp_static
        OpenSSL::Crypto
        OpenSSL::SSL
        secp256k1
    )
    link_zstd_if_needed(utreexo_checkpoint_mutator)
    target_include_directories(utreexo_checkpoint_mutator PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/src
    )
    if(APPLE)
        target_link_libraries(utreexo_checkpoint_mutator PRIVATE
            "-framework Security"
            "-framework CoreFoundation"
        )
    endif()
    message(STATUS "  ✓ utreexo_checkpoint_mutator built")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/header_store_backlog_injector.cpp)
    add_executable(header_store_backlog_injector
        header_store_backlog_injector.cpp
        ${CMAKE_SOURCE_DIR}/src/consensus/header_chain.cpp
        ${CMAKE_SOURCE_DIR}/src/consensus/header_store.cpp
    )
    target_link_libraries(header_store_backlog_injector PRIVATE
        dinero_consensus
        dinero_wallet
        dinero_crypto
        RocksDB::rocksdb
        secp256k1
    )
    link_zstd_if_needed(header_store_backlog_injector)
    target_include_directories(header_store_backlog_injector PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/src
    )
    if(APPLE)
        target_link_libraries(header_store_backlog_injector PRIVATE
            "-framework Security"
            "-framework CoreFoundation"
        )
    endif()
    message(STATUS "  ✓ header_store_backlog_injector built")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/shielded_tip_marker_mutator.cpp)
    add_executable(shielded_tip_marker_mutator
        shielded_tip_marker_mutator.cpp
        ${CMAKE_SOURCE_DIR}/src/storage/chain_db.cpp
        ${CMAKE_SOURCE_DIR}/src/primitives/block.cpp
        ${CMAKE_SOURCE_DIR}/src/primitives/transaction.cpp
        ${CMAKE_SOURCE_DIR}/src/primitives/transaction_serializer.cpp
        ${CMAKE_SOURCE_DIR}/src/primitives/uint256.cpp
        ${CMAKE_SOURCE_DIR}/src/consensus/undo.cpp
        ${CMAKE_SOURCE_DIR}/src/common/logger.cpp
        ${CMAKE_SOURCE_DIR}/src/common/json_logger.cpp
        ${CMAKE_SOURCE_DIR}/src/common/sha256d.cpp
        ${CMAKE_SOURCE_DIR}/src/consensus/chainwork.cpp
    )
    target_link_libraries(shielded_tip_marker_mutator PRIVATE
        dinero_consensus
        dinero_crypto
        RocksDB::rocksdb
        jsoncpp_static
        OpenSSL::Crypto
        OpenSSL::SSL
        secp256k1
    )
    link_zstd_if_needed(shielded_tip_marker_mutator)
    target_include_directories(shielded_tip_marker_mutator PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/src
    )
    if(APPLE)
        target_link_libraries(shielded_tip_marker_mutator PRIVATE
            "-framework Security"
            "-framework CoreFoundation"
        )
    endif()
    message(STATUS "  ✓ shielded_tip_marker_mutator built")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/shielded_tip_marker_probe.cpp)
    add_executable(shielded_tip_marker_probe
        shielded_tip_marker_probe.cpp
        ${CMAKE_SOURCE_DIR}/src/storage/chain_db.cpp
        ${CMAKE_SOURCE_DIR}/src/storage/block_storage.cpp
        ${CMAKE_SOURCE_DIR}/src/storage/disk_space_monitor.cpp
        ${CMAKE_SOURCE_DIR}/src/primitives/block.cpp
        ${CMAKE_SOURCE_DIR}/src/primitives/transaction.cpp
        ${CMAKE_SOURCE_DIR}/src/primitives/transaction_serializer.cpp
        ${CMAKE_SOURCE_DIR}/src/primitives/uint256.cpp
        ${CMAKE_SOURCE_DIR}/src/consensus/undo.cpp
        ${CMAKE_SOURCE_DIR}/src/common/logger.cpp
        ${CMAKE_SOURCE_DIR}/src/common/json_logger.cpp
        ${CMAKE_SOURCE_DIR}/src/common/sha256d.cpp
        ${CMAKE_SOURCE_DIR}/src/consensus/chainwork.cpp
    )
    target_link_libraries(shielded_tip_marker_probe PRIVATE
        dinero_consensus
        dinero_crypto
        dinero_shielded
        RocksDB::rocksdb
        jsoncpp_static
        sqlite3
        OpenSSL::Crypto
        OpenSSL::SSL
        secp256k1
    )
    link_zstd_if_needed(shielded_tip_marker_probe)
    target_include_directories(shielded_tip_marker_probe PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/src
    )
    if(APPLE)
        target_link_libraries(shielded_tip_marker_probe PRIVATE
            "-framework Security"
            "-framework CoreFoundation"
        )
    endif()
    message(STATUS "  ✓ shielded_tip_marker_probe built")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/shielded_tx_builder.cpp)
    add_executable(shielded_tx_builder
        shielded_tx_builder.cpp
        ${CMAKE_SOURCE_DIR}/src/primitives/transaction.cpp
        ${CMAKE_SOURCE_DIR}/src/primitives/transaction_serializer.cpp
        ${CMAKE_SOURCE_DIR}/src/primitives/uint256.cpp
        ${CMAKE_SOURCE_DIR}/src/common/sha256d.cpp
    )
    target_link_libraries(shielded_tx_builder PRIVATE
        dinero_consensus
        dinero_crypto
        dinero_shielded
        jsoncpp_static
        OpenSSL::Crypto
        OpenSSL::SSL
        secp256k1
    )
    target_include_directories(shielded_tx_builder PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/src
    )
    if(APPLE)
        target_link_libraries(shielded_tx_builder PRIVATE
            "-framework Security"
            "-framework CoreFoundation"
        )
    endif()
    message(STATUS "  ✓ shielded_tx_builder built")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_contaminated_checkpoint_recovery.sh)
    add_test(
        NAME CsnContaminatedCheckpointRecovery
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_contaminated_checkpoint_recovery.sh
    )
    set_tests_properties(CsnContaminatedCheckpointRecovery PROPERTIES
        LABELS "integration;utreexo;csn;checkpoint;recovery;upgrade"
        TIMEOUT 420
    )
    message(STATUS "  ✓ CsnContaminatedCheckpointRecovery registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_rpc_shield_e2e.sh)
    add_test(
        NAME ShieldedRpcShieldEndToEnd
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_rpc_shield_e2e.sh
    )
    set_tests_properties(ShieldedRpcShieldEndToEnd PROPERTIES
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        LABELS "integration;shielded;rpc;wallet;phase3-wave3b"
        TIMEOUT 240
    )
    message(STATUS "  ✓ ShieldedRpcShieldEndToEnd registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_rpc_unshield_e2e.sh)
    add_test(
        NAME ShieldedRpcUnshieldEndToEnd
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_rpc_unshield_e2e.sh
    )
    set_tests_properties(ShieldedRpcUnshieldEndToEnd PROPERTIES
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        LABELS "integration;shielded;rpc;wallet;phase3-wave3c"
        TIMEOUT 240
    )
    message(STATUS "  ✓ ShieldedRpcUnshieldEndToEnd registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_rpc_transfer_e2e.sh)
    add_test(
        NAME ShieldedRpcTransferEndToEnd
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_rpc_transfer_e2e.sh
    )
    set_tests_properties(ShieldedRpcTransferEndToEnd PROPERTIES
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        LABELS "integration;shielded;rpc;wallet;phase3-wave3d"
        TIMEOUT 240
    )
    message(STATUS "  ✓ ShieldedRpcTransferEndToEnd registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_wallet_reject_rollback.sh)
    add_test(
        NAME ShieldedWalletRejectRollback
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_wallet_reject_rollback.sh
    )
    set_tests_properties(ShieldedWalletRejectRollback PROPERTIES
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        LABELS "integration;shielded;rpc;wallet;persistence"
        TIMEOUT 600
        RUN_SERIAL TRUE
    )
    message(STATUS "  ✓ ShieldedWalletRejectRollback (#321) registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_wallet_authoritative_mnemonic.sh)
    add_test(
        NAME WalletAuthoritativeMnemonic
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_wallet_authoritative_mnemonic.sh
    )
    # Deliberately not integration-labeled: this short daemon test must execute
    # in the main CI ctest lane instead of disappearing behind label exclusion.
    set_tests_properties(WalletAuthoritativeMnemonic PROPERTIES
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        LABELS "wallet;backup;regression;e2e"
        TIMEOUT 240
        RUN_SERIAL TRUE
    )
    message(STATUS "  ✓ WalletAuthoritativeMnemonic (#520) registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_rpc_transfer_multi_e2e.sh)
    add_test(
        NAME ShieldedRpcTransferMultiEndToEnd
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_rpc_transfer_multi_e2e.sh
    )
    set_tests_properties(ShieldedRpcTransferMultiEndToEnd PROPERTIES
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        LABELS "integration;shielded;rpc;wallet;phase3-wave3e"
        TIMEOUT 240
    )
    message(STATUS "  ✓ ShieldedRpcTransferMultiEndToEnd registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_rpc_getaddress.sh)
    add_test(
        NAME ShieldedRpcGetAddress
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_rpc_getaddress.sh
    )
    set_tests_properties(ShieldedRpcGetAddress PROPERTIES
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        LABELS "integration;shielded;rpc;wallet;phase5-wave3c"
        TIMEOUT 120
    )
    message(STATUS "  ✓ ShieldedRpcGetAddress registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_rpc_transfer_addressed_e2e.sh)
    add_test(
        NAME ShieldedRpcTransferAddressedEndToEnd
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_rpc_transfer_addressed_e2e.sh
    )
    set_tests_properties(ShieldedRpcTransferAddressedEndToEnd PROPERTIES
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        LABELS "integration;shielded;rpc;wallet;phase5-wave3d"
        TIMEOUT 240
    )
    message(STATUS "  ✓ ShieldedRpcTransferAddressedEndToEnd registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_rpc_transfer_addressed_detect_e2e.sh)
    add_test(
        NAME ShieldedRpcTransferAddressedDetectEndToEnd
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_rpc_transfer_addressed_detect_e2e.sh
    )
    set_tests_properties(ShieldedRpcTransferAddressedDetectEndToEnd PROPERTIES
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        LABELS "integration;shielded;rpc;wallet;phase5-wave3e"
        TIMEOUT 240
    )
    message(STATUS "  ✓ ShieldedRpcTransferAddressedDetectEndToEnd registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_outgoing_recovery_lifecycle.sh)
    add_test(
        NAME ShieldedOutgoingRecoveryLifecycle
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_outgoing_recovery_lifecycle.sh
    )
    set_tests_properties(ShieldedOutgoingRecoveryLifecycle PROPERTIES
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        LABELS "integration;shielded;wallet;outgoing-view;restart;reorg;mandatory"
        TIMEOUT 1200
        RUN_SERIAL TRUE
    )
    message(STATUS "  ✓ ShieldedOutgoingRecoveryLifecycle registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_outputs_rpc_feed.sh)
    add_test(
        NAME ShieldedOutputsRpcFeed
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_outputs_rpc_feed.sh
    )
    set_tests_properties(ShieldedOutputsRpcFeed PROPERTIES
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        LABELS "integration;shielded;rpc;m2"
        TIMEOUT 240
    )
    message(STATUS "  ✓ ShieldedOutputsRpcFeed registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_tip_marker_restart_equivalence.sh)
    add_test(
        NAME ShieldedTipMarkerRestartEquivalence
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_tip_marker_restart_equivalence.sh
    )
    set_tests_properties(ShieldedTipMarkerRestartEquivalence PROPERTIES
        LABELS "integration;restart;shielded;canonicality;shielded-canonical-recovery"
        TIMEOUT 300
    )
    # Supply the helper binaries the same way the daemon-spawning tests get
    # DINEROD. Without this the script can only guess at ${ROOT_DIR}/build/...,
    # which breaks for any build directory not literally named "build".
    if(TARGET shielded_tip_marker_mutator AND TARGET shielded_tip_marker_probe
       AND TARGET test_shielded_reindex_equivalence)
        set_tests_properties(ShieldedTipMarkerRestartEquivalence PROPERTIES
            ENVIRONMENT
              "MARKER_MUTATOR=$<TARGET_FILE:shielded_tip_marker_mutator>;MARKER_PROBE=$<TARGET_FILE:shielded_tip_marker_probe>;FIXTURE_BUILDER=$<TARGET_FILE:test_shielded_reindex_equivalence>"
        )
    endif()
    message(STATUS "  ✓ ShieldedTipMarkerRestartEquivalence registered")
endif()

# Forest checkpoint delta campaign phase 1: every-N checkpoint writer
# (docs/design/forest-checkpoint-deltas.md)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_utreexo_checkpoint_interval.sh)
    add_test(
        NAME UtreexoCheckpointInterval
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_utreexo_checkpoint_interval.sh
    )
    set_tests_properties(UtreexoCheckpointInterval PROPERTIES
        LABELS "integration;daemon;utreexo;forest-checkpoint-deltas"
        TIMEOUT 300
    )
    message(STATUS "  ✓ UtreexoCheckpointInterval registered")
endif()

# Forest checkpoint delta campaign phase 2: restart via checkpoint + UD
# sidecar replay, plus the unified-batch crash boundary
# (docs/design/forest-checkpoint-deltas.md)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_utreexo_delta_replay_restart.sh)
    add_test(
        NAME UtreexoDeltaReplayRestart
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_utreexo_delta_replay_restart.sh
    )
    set_tests_properties(UtreexoDeltaReplayRestart PROPERTIES
        LABELS "integration;daemon;utreexo;restart;forest-checkpoint-deltas"
        TIMEOUT 420
    )
    message(STATUS "  ✓ UtreexoDeltaReplayRestart registered")
endif()

# Forest checkpoint delta campaign phase 3: mixed-signal restart torture
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_utreexo_delta_torture.sh)
    add_test(
        NAME UtreexoDeltaTorture
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_utreexo_delta_torture.sh
    )
    set_tests_properties(UtreexoDeltaTorture PROPERTIES
        LABELS "integration;daemon;utreexo;restart;torture;forest-checkpoint-deltas"
        TIMEOUT 900
    )
    message(STATUS "  ✓ UtreexoDeltaTorture registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_daemon_restart_equivalence.sh)
    add_test(
        NAME ShieldedDaemonRestartEquivalence
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_daemon_restart_equivalence.sh
    )
    set_tests_properties(ShieldedDaemonRestartEquivalence PROPERTIES
        LABELS "integration;restart;shielded;daemon;canonicality;phase2-shielded-canonical-recovery"
        TIMEOUT 420
    )
    message(STATUS "  ✓ ShieldedDaemonRestartEquivalence registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_tip_persist_restart_equivalence.sh)
    add_test(
        NAME ShieldedTipPersistRestartEquivalence
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_tip_persist_restart_equivalence.sh
    )
    set_tests_properties(ShieldedTipPersistRestartEquivalence PROPERTIES
        LABELS "integration;restart;shielded;daemon;canonicality;phase2-shielded-canonical-recovery"
        TIMEOUT 420
    )
    message(STATUS "  ✓ ShieldedTipPersistRestartEquivalence registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_reorg_disconnect_restart_equivalence.sh)
    add_test(
        NAME ShieldedReorgDisconnectRestartEquivalence
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_reorg_disconnect_restart_equivalence.sh
    )
    set_tests_properties(ShieldedReorgDisconnectRestartEquivalence PROPERTIES
        LABELS "integration;restart;shielded;daemon;canonicality;phase2-shielded-canonical-recovery"
        TIMEOUT 480
    )
    message(STATUS "  ✓ ShieldedReorgDisconnectRestartEquivalence registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_reorg_second_restart_invalidity_equivalence.sh)
    add_test(
        NAME ShieldedReorgSecondRestartInvalidityEquivalence
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_reorg_second_restart_invalidity_equivalence.sh
    )
    set_tests_properties(ShieldedReorgSecondRestartInvalidityEquivalence PROPERTIES
        LABELS "integration;restart;shielded;daemon;canonicality;phase2-shielded-canonical-recovery"
        TIMEOUT 540
    )
    message(STATUS "  ✓ ShieldedReorgSecondRestartInvalidityEquivalence registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_bridge_csn_historical_range_soak.sh)
    add_test(
        NAME BridgeCsnHistoricalRangeSoak
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_bridge_csn_historical_range_soak.sh
    )
    set_tests_properties(BridgeCsnHistoricalRangeSoak PROPERTIES
        LABELS "integration;p2p;utreexo;bridge;csn;historical;soak"
        TIMEOUT 600
    )
    message(STATUS "  ✓ BridgeCsnHistoricalRangeSoak registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_sync_live_spend_traffic.sh)
    add_test(
        NAME CsnSyncLiveSpendTraffic
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_sync_live_spend_traffic.sh
    )
    set_tests_properties(CsnSyncLiveSpendTraffic PROPERTIES
        LABELS "integration;utreexo;bridge;csn;live-traffic;sync"
        TIMEOUT 540
    )
    message(STATUS "  ✓ CsnSyncLiveSpendTraffic registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_archival_mainnet_replay.sh)
    add_test(
        NAME CsnArchivalMainnetReplay
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_archival_mainnet_replay.sh
    )
    set_tests_properties(CsnArchivalMainnetReplay PROPERTIES
        LABELS "integration;utreexo;bridge;csn;external;mainnet;archival;soak"
        TIMEOUT 2700
    )
    message(STATUS "  ✓ CsnArchivalMainnetReplay registered")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_utreexo_mempool_canonical_separation.sh)
    add_test(
        NAME UtreexoMempoolCanonicalSeparation
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_utreexo_mempool_canonical_separation.sh
    )
    set_tests_properties(UtreexoMempoolCanonicalSeparation PROPERTIES
        LABELS "integration;utreexo;mempool;restart;wallet;canonical-state"
        TIMEOUT 300
    )
    message(STATUS "  ✓ UtreexoMempoolCanonicalSeparation registered")
endif()

# Phase 2 of the shielded reorg invertibility plan
# (docs/specs/shielded_reorg_invertibility_audit.md). Walks Connect /
# Disconnect / Connect across a regtest reorg and asserts the
# composite (utreexo + shielded tree + nullifiers + anchor history)
# state hash returns to its original value.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_reorg_invertibility.sh)
    add_test(
        NAME ShieldedReorgInvertibility
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_reorg_invertibility.sh
    )
    set_tests_properties(ShieldedReorgInvertibility PROPERTIES
        LABELS "integration;shielded;reorg;invertibility;canonical-state"
        TIMEOUT 300
    )
    message(STATUS "  ✓ ShieldedReorgInvertibility registered")
endif()

# state_commitment_v1 evidence: the shielded-only root must agree across nodes
# that built their state independently, and must be invertible across a deep
# reorg that disconnects real shielded transactions.
#
# Distinct from ShieldedReorgInvertibility above, which runs ONE node over a
# chain with no shielded activity — so its nullifier set stays empty and is
# never exercised. This one shields, unshields (producing a real nullifier),
# then reorgs through all of it on two peered nodes.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_root_multinode_deep_reorg.sh)
    add_test(
        NAME ShieldedRootMultinodeDeepReorg
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_root_multinode_deep_reorg.sh
    )
    set_tests_properties(ShieldedRootMultinodeDeepReorg PROPERTIES
        LABELS "integration;shielded;reorg;invertibility;canonical-state;state-commitment"
        TIMEOUT 900
    )
    message(STATUS "  ✓ ShieldedRootMultinodeDeepReorg registered")
endif()

# Shielded epoch reset (hard-fork cutover) boundary acceptance test. Drives a
# regtest daemon (cutover forced low via --consensus-shielded-epoch-reset-height)
# across the reset with a populated pre-cutover pool, then asserts: pre-cutover
# notes are unspendable; reorg-across-H is a perfect inverse; restart rehydrates
# the identical state (the ChainDB nullifier purge persisted — no resurrection);
# and reindex reproduces the live shieldedStateHash (no live-vs-reindex split).
# Mines >100 blocks (wallet coinbase maturity) + reindex, so allow a long timeout.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_epoch_reset_boundary.sh)
    add_test(
        NAME ShieldedEpochResetBoundary
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_epoch_reset_boundary.sh
    )
    set_tests_properties(ShieldedEpochResetBoundary PROPERTIES
        LABELS "integration;shielded;reorg;restart;reindex;epoch-reset;canonical-state"
        TIMEOUT 600
    )
    message(STATUS "  ✓ ShieldedEpochResetBoundary registered")
endif()

# Shielded epoch reset — STATELESS / CSN path acceptance test. A bridge node
# mines across the cutover and a stateless (--utreexo-stateless) node syncs
# across H and restarts past it, asserting brick-safety: it does not stall at the
# cutover (the reset applies on the stateless connect path) and restarts cleanly
# past H (the frontier/anchor blobs persist; the resurrection guard does not
# brick it). Two-node sync + restart, so allow a long timeout.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_epoch_reset_stateless.sh)
    add_test(
        NAME ShieldedEpochResetStateless
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_epoch_reset_stateless.sh
    )
    set_tests_properties(ShieldedEpochResetStateless PROPERTIES
        LABELS "integration;shielded;stateless;csn;restart;epoch-reset;canonical-state"
        TIMEOUT 600
    )
    message(STATUS "  ✓ ShieldedEpochResetStateless registered")
endif()

# #357: a CSN with real pre-reset nullifier rows crashes after the reset
# bookkeeping batch commits but before in-memory publication, then restarts
# offline. The test proves the purge, post-reset marker/blobs, canonical tip,
# and height index are one durable unit rather than a startup-bricking split.
# Nullifier-commit / tree-append crash boundary and the sqlite provenance
# policy. "ChainDB empty + sqlite populated" is produced BOTH by a legacy
# database and by the crash window; promoting the latter would make an
# unconnected block's nullifiers authoritative and its notes unspendable.
# Six promotion-boundary cases for state_commitment_v1. Requires BOTH the
# shielded root comparison and the AssumeUTXO scheduler fix, so it is run on
# the validation-only combined branch.
# Crash between the reconsider commit and re-activation: the operator decision
# is durable but unapplied. Restart must preserve it and still reach the tip.
# Deterministic TOCTOU barrier: proves ReconsiderBlock's activation_mutex_ is
# load-bearing. Removing that lock must make this test FAIL.
add_test(
    NAME GenerationToctouBarrier
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_generation_toctou_barrier.sh
)
set_tests_properties(GenerationToctouBarrier PROPERTIES
    ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
    LABELS "integration;reorg;invalidate;race;mandatory"
    TIMEOUT 900
)
message(STATUS "  ✓ GenerationToctouBarrier registered")

add_test(
    NAME ReconsiderRestartBoundary
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_reconsider_restart_boundary.sh
)
set_tests_properties(ReconsiderRestartBoundary PROPERTIES
    ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
    LABELS "integration;reorg;invalidate;crash;recovery"
    TIMEOUT 900
)
message(STATUS "  ✓ ReconsiderRestartBoundary registered")

add_test(
    NAME ShieldedPromotionBoundary
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_promotion_boundary.sh
)
set_tests_properties(ShieldedPromotionBoundary PROPERTIES
    ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>;PROMOTION_TEST_FRAGMENT_CONSOLE=1"
    LABELS "integration;shielded;assumeutxo;promotion;boundary"
    TIMEOUT 1800
)
message(STATUS "  ✓ ShieldedPromotionBoundary registered")

add_test(
    NAME ShieldedNullifierCrashBoundary
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_nullifier_crash_boundary.sh
)
set_tests_properties(ShieldedNullifierCrashBoundary PROPERTIES
    ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
    LABELS "integration;shielded;crash;recovery;provenance;nullifier"
    TIMEOUT 900
)
message(STATUS "  ✓ ShieldedNullifierCrashBoundary registered")

add_test(
    NAME CsnEpochResetCrashAtomicity
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_epoch_reset_crash_atomicity.sh
)
set_tests_properties(CsnEpochResetCrashAtomicity PROPERTIES
    ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
    LABELS "integration;shielded;stateless;csn;restart;crash;epoch-reset;canonical-state"
    TIMEOUT 600
)
message(STATUS "  ✓ CsnEpochResetCrashAtomicity registered")

# CSN shielded-spend sync regression: a stateless node must build the shielded
# tree/anchors/nullifiers during sync so it can validate a shielded spend
# (previously it early-returned before the shielded-apply section and failed
# anchor-invalid). Bridge mines a shield+unshield chain; the stateless node syncs
# it and its shieldedStateHash must match the full node's. Two-node, long timeout.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_shielded_spend_sync.sh)
    add_test(
        NAME CSNShieldedSpendSync
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_shielded_spend_sync.sh
    )
    set_tests_properties(CSNShieldedSpendSync PROPERTIES
        LABELS "integration;shielded;stateless;csn;canonical-state"
        TIMEOUT 600
    )
    message(STATUS "  ✓ CSNShieldedSpendSync registered")
endif()

# CSN ConnectTip stateless-recovery shielded-apply (#356). Deterministically
# reaches ConnectTip's crash-recovery/replay branch (guard current_commitment ==
# accumulator_root_before, INFO "Stateless replay path") via the regtest-only
# fault-injection hook (DINERO_DEBUG_ABORT_AFTER_STORE_HEIGHT): a CSN stores a
# shielded-bearing block H (an unshield/nullifier block) then _exit(70) before
# connecting it; on restart ActivateBestChain connects H through the recovery
# branch. Asserts the branch fired for H, and that the recovery-applied shielded
# state converges with the full node (shieldedStateHash) and accepts a subsequent
# shielded spend. Neuter-proven (reverting the branch's apply diverges/stalls).
# Two-node bridge+CSN, restart, long timeout.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_recovery_shielded_apply.sh)
    add_test(
        NAME CSNRecoveryShieldedApply
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_recovery_shielded_apply.sh
    )
    set_tests_properties(CSNRecoveryShieldedApply PROPERTIES
        LABELS "integration;shielded;stateless;csn;recovery;crash;canonical-state"
        TIMEOUT 900
    )
    message(STATUS "  ✓ CSNRecoveryShieldedApply registered")
endif()

if(UNIX)
    add_test(NAME IntegrationPortRange COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_port_alloc.sh)
    set_tests_properties(IntegrationPortRange PROPERTIES LABELS "integration;harness" TIMEOUT 120)
endif()

# CSN shielded REORG invertibility (the e2e teeth). A stateless node must survive
# a reorg whose disconnected AND replayed branches carry real shielded spends and
# end byte-identical to a full node. Leg A: reorg invertibility (CSN sh==bridge);
# Leg B: double-spend of a note whose nullifier entered CSN state via a replayed
# block is rejected (nullifier-duplicate); Leg C: reorg across the epoch-reset
# height converges (gates the bookkeeping reset RecordRoot fix); Leg D: a second reorg
# disconnects replay-connected blocks with no "Missing undo data". Uses the
# deterministic shielded_tx_builder so a note's nullifier is reproducible across
# branches. Two-node bridge+CSN, long timeout.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_shielded_reorg_invertibility.sh)
    add_test(
        NAME CSNShieldedReorgInvertibility
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_shielded_reorg_invertibility.sh
    )
    set_tests_properties(CSNShieldedReorgInvertibility PROPERTIES
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>;BUILDER=$<TARGET_FILE:shielded_tx_builder>"
        LABELS "integration;shielded;stateless;csn;reorg;invertibility;canonical-state"
        TIMEOUT 900
        RUN_SERIAL TRUE
    )
    message(STATUS "  ✓ CSNShieldedReorgInvertibility registered")
endif()

# Companion to ShieldedReorgInvertibility. Same property assertion
# (composite state hash invariance) but exercised through the copy-
# then-reindex code path that the in-place reindex test cannot
# reach. See test header comment for explicit scope: catches
# regressions in the new-binary reindex path on chains the new
# binary builds; does NOT pin the actual LA 2026-04-28 9291-style
# pre-fix-drift failure (audit gap #10 — needs a canned drifted
# fixture or a debug-only "inject v2 serialize" knob).
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_reindex_copied_datadir.sh)
    add_test(
        NAME ReindexCopiedDatadir
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_reindex_copied_datadir.sh
    )
    set_tests_properties(ReindexCopiedDatadir PROPERTIES
        LABELS "integration;reindex;reorg;invertibility;canonical-state"
        TIMEOUT 360
    )
    message(STATUS "  ✓ ReindexCopiedDatadir registered")
endif()

# Commit #6 of the offline --rebuild-undo-range series: end-to-end
# integration test pinning the operator-visible properties of
# `--rebuild-undo-range` against a real regtest dinerod.
#   * dry-run maps holes but writes nothing (rev*.dat sha256 unchanged)
#   * write mode rebuilds holes (manifest reports rebuilt; rev*.dat grew)
#   * rebuilt undo survives daemon restart + chain advancement
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_rebuild_undo_range.sh)
    add_test(
        NAME RebuildUndoRange
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_rebuild_undo_range.sh
    )
    set_tests_properties(RebuildUndoRange PROPERTIES
        LABELS "integration;reindex;undo-rebuild;chainstate-recovery"
        TIMEOUT 240
    )
    message(STATUS "  ✓ RebuildUndoRange registered")
endif()

# Commit #7 of the offline --rebuild-undo-range series: crash oracles
# pinning the interruption guarantees of the rebuilder's LIVE write
# path. Two named hooks fire on regtest only:
#   * rebuild_after_live_writeUndo_before_metadata_commit  → no
#     dishonest metadata; orphan bytes in rev*.dat are harmless
#   * rebuild_after_live_metadata_commit                   → durable
#     consistent undo; restart sees the rebuilt bytes cleanly
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_rebuild_undo_range_crash_oracles.sh)
    add_test(
        NAME RebuildUndoRangeCrashOracles
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_rebuild_undo_range_crash_oracles.sh
    )
    set_tests_properties(RebuildUndoRangeCrashOracles PROPERTIES
        LABELS "integration;reindex;undo-rebuild;chainstate-recovery;crash-oracle"
        TIMEOUT 240
    )
    message(STATUS "  ✓ RebuildUndoRangeCrashOracles registered")
endif()

# Phase 3a D3 expanded matrix. ShieldedReorgInvertibility runs in
# four registered configurations:
#   _AtomicPersistOff  — flag off (default ShieldedReorgInvertibility above
#                         already covers this; registered explicitly here so
#                         CI logs distinguish the variants by name)
#   _AtomicPersistOn   — flag on for the whole chain
#   _AtomicPersistToggleOnToOff — start with flag on, mid-chain restart with
#                                  flag off
#   _AtomicPersistToggleOffToOn — start with flag off, mid-chain restart with
#                                  flag on
# Each is a separate registered target so a regression in any one
# configuration trips CI loud independently of the others.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_reorg_invertibility.sh)
    add_test(
        NAME ShieldedReorgInvertibility_AtomicPersistOn
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_reorg_invertibility.sh
    )
    set_tests_properties(ShieldedReorgInvertibility_AtomicPersistOn PROPERTIES
        ENVIRONMENT "ATOMIC_PERSIST=1"
        LABELS "integration;shielded;reorg;invertibility;canonical-state;phase3a"
        TIMEOUT 300
    )
    message(STATUS "  ✓ ShieldedReorgInvertibility_AtomicPersistOn registered")

    add_test(
        NAME ShieldedReorgInvertibility_AtomicPersistToggleOnToOff
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_reorg_invertibility.sh
    )
    set_tests_properties(ShieldedReorgInvertibility_AtomicPersistToggleOnToOff PROPERTIES
        ENVIRONMENT "ATOMIC_PERSIST=1;ATOMIC_PERSIST_TOGGLE=1"
        LABELS "integration;shielded;reorg;invertibility;canonical-state;phase3a"
        TIMEOUT 300
    )
    message(STATUS "  ✓ ShieldedReorgInvertibility_AtomicPersistToggleOnToOff registered")

    add_test(
        NAME ShieldedReorgInvertibility_AtomicPersistToggleOffToOn
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_reorg_invertibility.sh
    )
    set_tests_properties(ShieldedReorgInvertibility_AtomicPersistToggleOffToOn PROPERTIES
        ENVIRONMENT "ATOMIC_PERSIST=0;ATOMIC_PERSIST_TOGGLE=1"
        LABELS "integration;shielded;reorg;invertibility;canonical-state;phase3a"
        TIMEOUT 300
    )
    message(STATUS "  ✓ ShieldedReorgInvertibility_AtomicPersistToggleOffToOn registered")
endif()

# Phase 3a flag-on coverage for the copy-then-reindex path. The
# baseline ReindexCopiedDatadir target above runs with the flag
# default-off; this sibling forces it on so a regression in the
# copy-reindex path under the new code trips CI loud.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_reindex_copied_datadir.sh)
    add_test(
        NAME ReindexCopiedDatadir_AtomicPersistOn
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_reindex_copied_datadir.sh
    )
    set_tests_properties(ReindexCopiedDatadir_AtomicPersistOn PROPERTIES
        ENVIRONMENT "ATOMIC_PERSIST=1"
        LABELS "integration;reindex;reorg;invertibility;canonical-state;phase3a"
        TIMEOUT 360
    )
    message(STATUS "  ✓ ReindexCopiedDatadir_AtomicPersistOn registered")
endif()

# Phase 3a D4 contract test — ConsensusWriteBatch destructor must
# never fire its leak panic during normal Commit-side operation.
# (The harder half — actually leak the batch and assert the
# expected response per build mode — needs a debug knob that lands
# in phase 3b alongside the §3.1 journal row.)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_consensus_write_batch_leak.sh)
    add_test(
        NAME ConsensusWriteBatchLeak
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_consensus_write_batch_leak.sh
    )
    set_tests_properties(ConsensusWriteBatchLeak PROPERTIES
        LABELS "core-heavy-smoke;consensus-batch-smoke;reorg;invertibility;phase3a"
        TIMEOUT 240
    )
    message(STATUS "  ✓ ConsensusWriteBatchLeak registered")
endif()

# Phase 3b step 5 — crash-injection coverage for the §1 atomic-unit
# law in ConnectTip's unified batch. Crashes at two boundaries
# (pre-batch and post-batch) and asserts every container's height
# is aligned at restart, with safe mode NOT active. Two ctests:
# baseline (flag-off) and AtomicPersistOn (flag-on) so a regression
# in the journal-row atomicity trips CI independently.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_unified_batch_atomicity.sh)
    add_test(
        NAME UnifiedBatchAtomicity
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_unified_batch_atomicity.sh
    )
    set_tests_properties(UnifiedBatchAtomicity PROPERTIES
        ENVIRONMENT "ATOMIC_PERSIST=0"
        LABELS "core-heavy-smoke;integration;restart;chainstate;canonicality;phase3b;atomic-unit"
        TIMEOUT 360
    )
    message(STATUS "  ✓ UnifiedBatchAtomicity registered")

    add_test(
        NAME UnifiedBatchAtomicity_AtomicPersistOn
        COMMAND ${CMAKE_COMMAND} -E env
            "DINEROD=$<TARGET_FILE:dinerod>"
            ${CMAKE_CURRENT_SOURCE_DIR}/test_unified_batch_atomicity.sh
    )
    set_tests_properties(UnifiedBatchAtomicity_AtomicPersistOn PROPERTIES
        ENVIRONMENT "ATOMIC_PERSIST=1"
        LABELS "core-heavy-smoke;integration;restart;chainstate;canonicality;phase3b;atomic-unit"
        TIMEOUT 360
    )
    message(STATUS "  ✓ UnifiedBatchAtomicity_AtomicPersistOn registered")
endif()

# Phase 3b precondition for step 6 (recovery-maze deletion). Crashes
# at the "after_unified_batch_before_frontier_write" hook, exercising
# the boundary between the unified WriteBatch commit (carrying the
# ShieldedTipMarker, frontier blob, and — flag-on — journal row) and
# the legacy std::ofstream flat-file frontier write. With option 1
# (frontier blob in the unified batch), startup loads the frontier
# from ChainDB and the legacy flat file is a fallback only — the
# marker-vs-frontier gap that motivated the test is closed
# structurally, so both flag-off and flag-on must pass.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_frontier_write_gap_recovery.sh)
    add_test(
        NAME FrontierWriteGapRecovery
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_frontier_write_gap_recovery.sh
    )
    set_tests_properties(FrontierWriteGapRecovery PROPERTIES
        ENVIRONMENT "ATOMIC_PERSIST=0"
        LABELS "integration;restart;chainstate;canonicality;phase3b;recovery-precondition"
        TIMEOUT 240
    )
    message(STATUS "  ✓ FrontierWriteGapRecovery registered")

    add_test(
        NAME FrontierWriteGapRecovery_AtomicPersistOn
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_frontier_write_gap_recovery.sh
    )
    set_tests_properties(FrontierWriteGapRecovery_AtomicPersistOn PROPERTIES
        ENVIRONMENT "ATOMIC_PERSIST=1"
        LABELS "integration;restart;chainstate;canonicality;phase3b;recovery-precondition"
        TIMEOUT 240
    )
    message(STATUS "  ✓ FrontierWriteGapRecovery_AtomicPersistOn registered")
endif()

# Audit gap #10 — synthesized LA-9291-style fixture. Uses the
# DINERO_FOREST_SERIALIZE_LEGACY_V2 debug knob in
# utreexo_accumulator.cpp to plant a v2-format on-disk forest
# checkpoint, then runs the new (v3 reader) binary's
# --reindex-chainstate over a copy of that datadir and asserts the
# composite reorg state hash is byte-equal. This is the
# closest reproducible regression for the actual LA failure
# without shipping a real mainnet datadir as a test fixture.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_reindex_legacy_v2_forest_fixture.sh)
    add_test(
        NAME ReindexLegacyV2ForestFixture
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_reindex_legacy_v2_forest_fixture.sh
    )
    set_tests_properties(ReindexLegacyV2ForestFixture PROPERTIES
        LABELS "integration;reindex;reorg;invertibility;canonical-state;gap10"
        TIMEOUT 360
    )
    message(STATUS "  ✓ ReindexLegacyV2ForestFixture registered")
endif()

# ═══════════════════════════════════════════════════════════════════════
# Utreexo Mining E2E Test - REMOVED (API changed to IConsensusUTXOSet)
# ═══════════════════════════════════════════════════════════════════════

# ═══════════════════════════════════════════════════════════════════════
# Cold-Start Consensus Validation Test
# ═══════════════════════════════════════════════════════════════════════

message(STATUS "Configuring cold-start consensus test...")

if(CURL_FOUND AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/cold_start_test.cpp)
    add_executable(test_cold_start
        cold_start_test.cpp
    )

    target_link_libraries(test_cold_start PRIVATE
        e2e_test_harness
        jsoncpp_static
        CURL::libcurl
        GTest::gtest
    )

    target_include_directories(test_cold_start PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/third_party/jsoncpp/include
    )

    # Registration is UNCONDITIONAL (issue #428) — see the MiningPolicyE2E block
    # above for why the old configure-time find_program gate could never fire in
    # CI.
    #
    # NOTE: this deliberately carries NO WORKING_DIRECTORY. PR #427 added one so
    # the harness's relative "./dinerod" would resolve; that mechanism is now
    # superseded. The harness takes the absolute daemon path from the DINEROD
    # environment variable below, so the test no longer depends on the process
    # working directory at all. Do not reintroduce a CWD assumption here.
    add_dependencies(test_cold_start dinerod)
    add_test(NAME ColdStartConsensus COMMAND test_cold_start)
    set_tests_properties(ColdStartConsensus PROPERTIES
        LABELS "e2e;consensus;cold-start;e2e-daemon"
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
        TIMEOUT 180
    )
    message(STATUS "  ✓ ColdStartConsensus registered (daemon: $<TARGET_FILE:dinerod>)")
endif()

# Disable the POSIX-only .sh ctest entries registered above when building on
# native Windows MSVC. cmd.exe has no /bin/bash on PATH, so otherwise ctest
# reports each as BAD_COMMAND and the gate fills with noise. Tests still run
# on Linux / macOS / MinGW / Cygwin. Set DISABLED inside the same subdirectory
# they were registered in — TEST queries from a parent scope don't always
# resolve names added via add_subdirectory in older CMake.
if(WIN32 AND NOT MINGW AND NOT CYGWIN)
    set(_dinero_integration_posix_only
        ParallelBlockDownloadTargeted LaggingPeerCatchupNoOrphans
        CrossSeedRestartReorgParity CrossSeedTeardownLifecycle
        ConnectTipRestartEquivalence
        ConsensusIntrospectionRpc MinorityTipHeaderRelay GetChainTipsValidFork
        D3FullUserTxMissingUndo UndoMetadataRestamp
        ReindexChainstateUtreexoEquivalence ReindexPromotionRestartEquivalence
        ReindexSingleInvocation
        InvalidityRestartSticky InvalidityCrashRestartEquivalence
        ReconsiderCrashRestartEquivalence InvalidityImportEquivalence
        TipPersistRestartEquivalence RecoveryMarkerRestartEquivalence
        ReorgMarkerAlignedRestartEquivalence InterruptedReorgFailSafe
        ReorgEventFeed
        HeaderCFRestartEquivalence HeaderFilterReplayEquivalence
        PositionIndexRestartEquivalence HeaderBacklogRestartEquivalence
        CompactBlockRelayE2E PeerMetadataRuntimeIdentity
        ChainIdentitySync P2PServiceNetworkControl
        RpcStopCleanShutdown DpiHeaderFilterProofFlow
        AddressBalanceMempoolOverlay AddressIndexCrossHRP
        AddressParentChildMempoolLifecycle
        TaprootSignRawTransactionRbfOverlay
        TaprootSignRawTransactionRbfConfirmation
        ParentChildRbfReplacementWithMempoolParent
        WalletCreateRawTransactionScriptPubKeyOutputs
        CovenantWalletMultinodeLifecycle
        ContextualLocksLifecycle
        WalletListUnspentExcludesMempoolSpent
        RbfPolicyReporting FilterCommitmentActivationBoundary
        ExternalMinerCoinbaseTxnFilterCommitment
        RestartChurnBoringnessGate
        BridgeCsnHistoricalSpendRelay CsnBridgeAssistedSpendFlow
        CsnSpendReorgReconciliation CsnContaminatedCheckpointRecovery
        ShieldedRpcShieldEndToEnd ShieldedRpcUnshieldEndToEnd
        ShieldedRpcTransferEndToEnd ShieldedRpcTransferMultiEndToEnd
        ShieldedRpcGetAddress ShieldedRpcTransferAddressedEndToEnd
        ShieldedRpcTransferAddressedDetectEndToEnd
        ShieldedOutgoingRecoveryLifecycle
        WalletAuthoritativeMnemonic
        ShieldedTipMarkerRestartEquivalence
        ShieldedDaemonRestartEquivalence
        ShieldedTipPersistRestartEquivalence
        ShieldedReorgDisconnectRestartEquivalence
        ShieldedReorgSecondRestartInvalidityEquivalence
        BridgeCsnHistoricalRangeSoak CsnSyncLiveSpendTraffic
        CsnArchivalMainnetReplay UtreexoMempoolCanonicalSeparation
        ShieldedReorgInvertibility ReindexCopiedDatadir
        RebuildUndoRange RebuildUndoRangeCrashOracles
        ShieldedReorgInvertibility_AtomicPersistOn
        ShieldedReorgInvertibility_AtomicPersistToggleOnToOff
        ShieldedReorgInvertibility_AtomicPersistToggleOffToOn
        ReindexCopiedDatadir_AtomicPersistOn
        ConsensusWriteBatchLeak UnifiedBatchAtomicity
        UnifiedBatchAtomicity_AtomicPersistOn
        FrontierWriteGapRecovery FrontierWriteGapRecovery_AtomicPersistOn
        ReindexLegacyV2ForestFixture
    )
    set(_dinero_disabled_count 0)
    foreach(_t IN LISTS _dinero_integration_posix_only)
        if(TEST ${_t})
            set_tests_properties(${_t} PROPERTIES DISABLED TRUE)
            math(EXPR _dinero_disabled_count "${_dinero_disabled_count} + 1")
        endif()
    endforeach()
    message(STATUS "  ⊘ Disabled ${_dinero_disabled_count} POSIX-only .sh integration tests on native Windows")
endif()

# Integration tests share host-level resources beyond their nominal RPC/P2P
# ports (daemon process limits, wallet sockets, and legacy fixed-path fixtures).
# Running two daemon topologies concurrently produces false failures and can
# make one test kill or connect to another test's node. RESOURCE_LOCK preserves
# parallelism for unit tests while admitting one integration topology at a time.
get_property(_dinero_integration_tests DIRECTORY PROPERTY TESTS)
if(_dinero_integration_tests)
    set_tests_properties(${_dinero_integration_tests} PROPERTIES
        RESOURCE_LOCK dinero_daemon_process
    )

    # Tell every integration script where THIS build put its binaries.
    #
    # Every script had to GUESS, and every guess list was rooted at
    # ${PROJECT_ROOT}/build. Running ctest against any other build directory
    # therefore failed on a path the caller never chose — 34 of 81 tests in the
    # integration/canonicality label set, purely from path resolution.
    #
    # This is the root fix: the build system knows these paths exactly, so it
    # supplies them instead of leaving scripts to search. The scripts' own
    # fallbacks stay in place for manual invocation outside ctest.
    #
    # APPEND, never plain set: a number of tests above already set ENVIRONMENT
    # (e.g. "DINEROD=$<TARGET_FILE:dinerod>"). Assigning the property here
    # would REPLACE theirs and silently break them — which is exactly what an
    # earlier revision of this block did, taking out HeaderBacklogRestart-
    # Equivalence and ShieldedTipMarkerRestartEquivalence.
    foreach(_t IN LISTS _dinero_integration_tests)
        set_property(TEST ${_t} APPEND PROPERTY ENVIRONMENT
            "DINEROD=$<TARGET_FILE:dinerod>")
        foreach(_helper
                utreexo_checkpoint_mutator
                shielded_tx_builder
                shielded_tip_marker_probe
                shielded_tip_marker_mutator
                header_store_backlog_injector)
            if(TARGET ${_helper})
                string(TOUPPER "${_helper}" _helper_upper)
                set_property(TEST ${_t} APPEND PROPERTY ENVIRONMENT
                    "${_helper_upper}=$<TARGET_FILE:${_helper}>")
            endif()
        endforeach()
        # Aliases for the shorter names the scripts actually read.
        if(TARGET shielded_tx_builder)
            set_property(TEST ${_t} APPEND PROPERTY ENVIRONMENT
                "BUILDER=$<TARGET_FILE:shielded_tx_builder>")
        endif()
        if(TARGET shielded_tip_marker_probe)
            set_property(TEST ${_t} APPEND PROPERTY ENVIRONMENT
                "SHIELDED_PROBE=$<TARGET_FILE:shielded_tip_marker_probe>")
        endif()
        if(TARGET utreexo_checkpoint_mutator)
            set_property(TEST ${_t} APPEND PROPERTY ENVIRONMENT
                "MUTATOR=$<TARGET_FILE:utreexo_checkpoint_mutator>")
        endif()
        if(TARGET header_store_backlog_injector)
            set_property(TEST ${_t} APPEND PROPERTY ENVIRONMENT
                "INJECTOR=$<TARGET_FILE:header_store_backlog_injector>")
        endif()
        if(TARGET test_shielded_reindex_equivalence)
            set_property(TEST ${_t} APPEND PROPERTY ENVIRONMENT
                "FIXTURE_BUILDER=$<TARGET_FILE:test_shielded_reindex_equivalence>")
        endif()
    endforeach()
    message(STATUS "  ✓ Integration tests receive binary paths via ENVIRONMENT")
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_auth_relay_lifecycle.sh)
    add_test(NAME ShieldedAuthRelayLifecycle
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_auth_relay_lifecycle.sh)
    set_tests_properties(ShieldedAuthRelayLifecycle PROPERTIES
      ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>;DINERO_TEST_REINDEX=1"
      LABELS "integration;shielded;p2p;wallet;utreexo;dnrs;restart;reorg;mandatory"
      TIMEOUT 2400 RUN_SERIAL TRUE)
    message(STATUS "  ✓ ShieldedAuthRelayLifecycle registered")
endif()

if(DINERO_ENABLE_COMPACT_REGTEST)
    add_test(NAME CompactPackageBoundaries
      COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_compact_package_boundaries.py)
    set_tests_properties(CompactPackageBoundaries PROPERTIES
      ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>;COMPACT_PACKAGE_BUILDER=$<TARGET_FILE:compact_package_builder>"
      LABELS "integration;compact-regtest;shielded;mempool;utreexo;mandatory"
      TIMEOUT 600 RUN_SERIAL TRUE)
    add_test(NAME CompactRegtestLifecycle
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_auth_relay_lifecycle.sh)
    set_tests_properties(CompactRegtestLifecycle PROPERTIES
      ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>;DINERO_TEST_COMPACT_HEIGHT=124"
      LABELS "integration;compact-regtest;shielded;utreexo;restart;reorg;reindex;mandatory"
      TIMEOUT 2400 RUN_SERIAL TRUE)
    foreach(timing_height IN ITEMS 123 124 125)
      add_test(NAME CompactTimingLifecycle${timing_height}
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_auth_relay_lifecycle.sh)
      set_tests_properties(CompactTimingLifecycle${timing_height} PROPERTIES
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>;DINERO_TEST_COMPACT_HEIGHT=124;SIXTY_SECOND_HEIGHT=${timing_height}"
        LABELS "integration;compact-regtest;consensus;shielded;utreexo;restart;reorg;reindex;mandatory"
        TIMEOUT 2400 RUN_SERIAL TRUE)
    endforeach()
    add_test(NAME CompactTimingExternalMining
      COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_state_commitment_mining.py)
    set_tests_properties(CompactTimingExternalMining PROPERTIES
      ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>;DINERO_TEST_COMPACT_TIMING=1"
      LABELS "integration;compact-regtest;consensus;mining;shielded;utreexo;mandatory"
      TIMEOUT 600 RUN_SERIAL TRUE)
endif()

# Gate D must run in the mandatory serial lane; missing Python is a failure,
# never a reason to silently omit the security gate from registration.
add_test(NAME SnapshotBindingMutations
  COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_snapshot_binding_mutations.py)
set_tests_properties(SnapshotBindingMutations PROPERTIES
  ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
  LABELS "integration;shielded;assumeutxo;snapshot;mandatory"
  TIMEOUT 600 RUN_SERIAL TRUE)

add_test(NAME SnapshotNullifierRestart
  COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_snapshot_nullifier_restart.py)
set_tests_properties(SnapshotNullifierRestart PROPERTIES
  ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
  LABELS "integration;shielded;assumeutxo;snapshot;restart;utreexo;mandatory"
  TIMEOUT 600 RUN_SERIAL TRUE)

add_test(NAME StatefulSnapshotRestart
  COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_stateful_snapshot_restart.py)
set_tests_properties(StatefulSnapshotRestart PROPERTIES
  ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
  LABELS "integration;assumeutxo;snapshot;restart;utreexo;mandatory"
  TIMEOUT 300 RUN_SERIAL TRUE)

add_test(NAME CSNSnapshotProofRestart
  COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_snapshot_proof_restart.py)
set_tests_properties(CSNSnapshotProofRestart PROPERTIES
  ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
  LABELS "integration;assumeutxo;snapshot;restart;utreexo;mandatory"
  TIMEOUT 300 RUN_SERIAL TRUE)

add_test(NAME CSNSnapshotHistory
  COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_snapshot_proof_restart.py)
set_tests_properties(CSNSnapshotHistory PROPERTIES
  ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>;CSN_SNAPSHOT_HISTORY=1"
  LABELS "integration;assumeutxo;snapshot;restart;reorg;utreexo;mandatory"
  TIMEOUT 600 RUN_SERIAL TRUE)

# Exercise the supported external/coordinator interfaces with DNRS enforced.
add_test(NAME StateCommitmentMining
  COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_state_commitment_mining.py)
set_tests_properties(StateCommitmentMining PROPERTIES
  ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
  LABELS "integration;shielded;mining;mandatory"
  TIMEOUT 240 RUN_SERIAL TRUE)

# Complete wallet lifecycle: both funding sources, locked restart/reorg recovery,
# covenant enforcement and the recipient's subsequent ordinary spend.
add_test(NAME PrivateCovenantLifecycle
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_private_covenant_lifecycle.sh)
set_tests_properties(PrivateCovenantLifecycle PROPERTIES
  ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
  LABELS "integration;shielded;covenant;wallet;restart;reorg;mandatory"
  TIMEOUT 2400 RUN_SERIAL TRUE)

# Proof RPC must not consult wallet-owned, asynchronously populated coin metadata.
add_test(NAME UtreexoBatchProofCanonicalCoins
  COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_utreexo_batch_canonical_coins.sh)
set_tests_properties(UtreexoBatchProofCanonicalCoins PROPERTIES
  ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
  LABELS "integration;rpc;utreexo;restart;reorg;mandatory"
  TIMEOUT 300 RUN_SERIAL TRUE)

add_test(NAME CsnManualInvalidation
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_manual_invalidation.py)
set_tests_properties(CsnManualInvalidation PROPERTIES
    ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
    LABELS "integration;csn;utreexo;reorg;mandatory"
    TIMEOUT 300 RUN_SERIAL TRUE)

add_test(NAME CsnStoredProofRetry
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_stored_proof_retry.py)
set_tests_properties(CsnStoredProofRetry PROPERTIES
    ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
    LABELS "integration;csn;utreexo;restart;reorg;mandatory"
    TIMEOUT 420 RUN_SERIAL TRUE)

add_test(NAME CsnWitnessBodyReplacement
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_witness_body_replacement.py)
set_tests_properties(CsnWitnessBodyReplacement PROPERTIES
    ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
    LABELS "integration;csn;utreexo;body-replacement;mandatory"
    TIMEOUT 420 RUN_SERIAL TRUE)

add_test(NAME FullWitnessBodyReplacement
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_full_witness_body_replacement.py)
set_tests_properties(FullWitnessBodyReplacement PROPERTIES
    ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
    LABELS "integration;utreexo;body-replacement;mandatory"
    TIMEOUT 420 RUN_SERIAL TRUE)

# Timing upgrade qualification is always registered and executed in the serial lane.
add_test(NAME SixtySecondActivation
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_sixty_second_activation.py)
set_tests_properties(SixtySecondActivation PROPERTIES
    ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
    LABELS "integration;consensus;csn;utreexo;restart;reorg;mandatory"
    TIMEOUT 600 RUN_SERIAL TRUE)
add_test(NAME SixtySecondShieldedLifecycle
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_auth_relay_lifecycle.sh)
set_tests_properties(SixtySecondShieldedLifecycle PROPERTIES
    ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>;DINERO_TEST_REINDEX=1;SIXTY_SECOND_HEIGHT=103"
    LABELS "integration;consensus;shielded;utreexo;dnrs;restart;reorg;mandatory"
    TIMEOUT 2400 RUN_SERIAL TRUE)

# Always executed in the normal serial lane, including compact-disabled builds.
add_test(NAME PowEnforcedRegtest
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_pow_enforced_regtest.py)
set_tests_properties(PowEnforcedRegtest PROPERTIES
    ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
    LABELS "integration;consensus;csn;utreexo;restart;reorg;mandatory"
    TIMEOUT 600 RUN_SERIAL TRUE)

# Combined migration + compact-proof + 60-second release qualification.
# Owned separately from the migration engine itself (see
# docs/design/combined-migration-release-qualification-harness.md): calls
# the reviewed, unmodified MigrateShieldedDatadirCopy engine through the
# migrate_shielded_datadir CLI driver (tools/migrate_shielded_datadir.cpp)
# against a real regtest-produced datadir, then continues mining/reorging/
# restarting the migrated candidate — closing the "actual migrated-daemon
# compact-proof plus 60-second restart/reorg/mining" gate explicitly named
# as remaining in docs/design/shielded-state-migration-engine.md and
# docs/design/shielded-migration-eligibility.md.
#
# Corrected 2026-09-19 after review found the first (bash) version would
# request compact activation against a compact-disabled build, which
# src/daemon/main.cpp explicitly rejects at startup. This test now REQUIRES
# DINERO_ENABLE_COMPACT_REGTEST — it does not silently degrade to ordinary
# shield/unshield coverage when compact isn't compiled in (the Python script
# itself also probes and raises a distinct, clear error if invoked against
# a build that lacks it, as defense in depth). Registered only in the same
# dedicated compact-enabled build as CompactTimingLifecycle123/124/125 above,
# never in an ordinary build's job.
if(UNIX AND NOT IOS AND DINERO_ENABLE_COMPACT_REGTEST
   AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test_combined_migration_release_qualification.py)
    add_test(NAME CombinedMigrationReleaseQualification
        COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_combined_migration_release_qualification.py)
    set_tests_properties(CombinedMigrationReleaseQualification PROPERTIES
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>;MIGRATE_TOOL=$<TARGET_FILE:migrate_shielded_datadir>"
        LABELS "integration;compact-regtest;shielded;migration;consensus;utreexo;restart;reorg;qualification;mandatory"
        TIMEOUT 2400 RUN_SERIAL TRUE)
    message(STATUS "  ✓ CombinedMigrationReleaseQualification registered")
endif()

add_test(NAME BlockAcceptorFeeLifecycle
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_block_acceptor_fees.py)
set_tests_properties(BlockAcceptorFeeLifecycle PROPERTIES
    ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
    LABELS "integration;consensus;csn;utreexo;mining;restart;reorg;mandatory"
    TIMEOUT 600 RUN_SERIAL TRUE)

add_test(NAME CsnCpfpDisconnect
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_cpfp_disconnect.py)
set_tests_properties(CsnCpfpDisconnect PROPERTIES
    ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
    LABELS "integration;consensus;csn;utreexo;restart;reorg;mandatory"
    TIMEOUT 600 RUN_SERIAL TRUE)

# Offline mutation is deliberately confined to an explicitly marked regtest
# fixture. This executable is never installed or linked into the daemon.
if(UNIX AND NOT IOS)
    add_executable(csn_replay_metadata_fixture
        ${CMAKE_SOURCE_DIR}/tests/tools/csn_replay_metadata_fixture.cpp
        ${CMAKE_SOURCE_DIR}/src/daemon/datadir_guard.cpp
        ${CMAKE_SOURCE_DIR}/src/common/logger.cpp)
    target_link_libraries(csn_replay_metadata_fixture PRIVATE
        dinero_chainstate dinero_shielded dinero_crypto RocksDB::rocksdb OpenSSL::Crypto)
    target_include_directories(csn_replay_metadata_fixture PRIVATE
        ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)
    add_test(NAME CsnReplayMetadataRecovery
        COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_replay_metadata_recovery.py)
    set_tests_properties(CsnReplayMetadataRecovery PROPERTIES
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>;CSN_REPLAY_FIXTURE=$<TARGET_FILE:csn_replay_metadata_fixture>;CSN_REPLAY_RECOVERY_SOURCE=peer"
        LABELS "integration;consensus;csn;utreexo;restart;reorg;mandatory"
        TIMEOUT 600 RUN_SERIAL TRUE)
    add_test(NAME CsnReplayMetadataLocalUndo
        COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_replay_metadata_recovery.py)
    set_tests_properties(CsnReplayMetadataLocalUndo PROPERTIES
        ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>;CSN_REPLAY_FIXTURE=$<TARGET_FILE:csn_replay_metadata_fixture>;CSN_REPLAY_RECOVERY_SOURCE=undo"
        LABELS "integration;consensus;csn;utreexo;restart;reorg;mandatory"
        TIMEOUT 600 RUN_SERIAL TRUE)
    foreach(markerless_restart IN ITEMS 0 1)
        if(markerless_restart EQUAL 0)
            set(markerless_name CsnMarkerlessSidecarSameProcess)
        else()
            set(markerless_name CsnMarkerlessSidecarRestart)
        endif()
        add_test(NAME ${markerless_name}
            COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_csn_markerless_upgrade.py)
        set_tests_properties(${markerless_name} PROPERTIES
            ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>;CSN_REPLAY_FIXTURE=$<TARGET_FILE:csn_replay_metadata_fixture>;CSN_MARKERLESS_RESTART=${markerless_restart}"
            LABELS "integration;consensus;csn;utreexo;restart;reorg;mandatory"
            TIMEOUT 600 RUN_SERIAL TRUE)
    endforeach()
endif()

if(TARGET test_shielded_migration_cohort)
  add_test(NAME ShieldedMigrationDaemonMarker
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_shielded_migration_daemon_marker.py)
  set_tests_properties(ShieldedMigrationDaemonMarker PROPERTIES
    ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>;MIGRATION_TEST_DRIVER=$<TARGET_FILE:test_shielded_migration_cohort>"
    LABELS "integration;storage;shielded;restart"
    TIMEOUT 300 RUN_SERIAL TRUE)
endif()

foreach(mode IN ITEMS ExplicitFee AutoFee)
  set(shield_args)
  if(mode STREQUAL "AutoFee")
    set(shield_args --auto-fee)
  endif()
  add_test(NAME ShieldWalletNotificationGap${mode}
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test_shield_wallet_notification_gap.py ${shield_args})
  set_tests_properties(ShieldWalletNotificationGap${mode} PROPERTIES
    ENVIRONMENT "DINEROD=$<TARGET_FILE:dinerod>"
    LABELS "integration;wallet;shielded;utreexo"
    TIMEOUT 600 RUN_SERIAL TRUE)
endforeach()

# Ordinary builds carry compact v1 validation even without CLI test overrides.
if(UNIX AND NOT IOS AND NOT DINERO_ENABLE_COMPACT_REGTEST AND TARGET dinerod)
  add_test(NAME CompactDefaultActivation
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/helpers/compact_regtest_gates.py
      $<TARGET_FILE:dinerod> $<TARGET_FILE:dinerod>
      ${CMAKE_SOURCE_DIR}/tests/vectors/compact_v6_v1/unshield.tx.hex
      --ordinary-only)
  set_tests_properties(CompactDefaultActivation PROPERTIES
    LABELS "integration;e2e;shielded;consensus;mandatory" TIMEOUT 120 RUN_SERIAL TRUE)
endif()

# These take the daemon from ENVIRONMENT; see PRE_ORCHARD_DINEROD in
# tests/CMakeLists.txt.
if(DINERO_SHIELDED_REGTEST_FORK AND TARGET dinerod)
    foreach(name IN ITEMS
        BlockAcceptorFeeLifecycle
        BridgeCsnHistoricalRangeSoak
        BridgeCsnHistoricalSpendRelay
        CSNRecoveryShieldedApply
        CSNShieldedReorgInvertibility
        CSNShieldedSpendSync
        CSNSnapshotHistory
        CSNSnapshotProofRestart
        CheckpointRetentionDaemon
        ColdStartConsensus
        CompactBlockRelayE2E
        CsnBridgeAssistedSpendFlow
        CsnContaminatedCheckpointRecovery
        CsnCpfpDisconnect
        CsnEpochResetCrashAtomicity
        CsnMarkerlessSidecarRestart
        CsnMarkerlessSidecarSameProcess
        CsnReplayMetadataLocalUndo
        CsnReplayMetadataRecovery
        CsnSpendReorgReconciliation
        CsnStoredProofRetry
        CsnSyncLiveSpendTraffic
        CsnWitnessBodyReplacement
        D3FullUserTxMissingUndo
        DeferredBaseChildForgedRoot
        ForkBlockStatusRestart
        FullWitnessBodyReplacement
        HeaderFilterReplayEquivalence
        MiningPolicyE2E
        PrivateCovenantLifecycle
        RebuildUndoRange
        ReindexChainstateUtreexoEquivalence
        ReindexPromotionRestartEquivalence
        ShieldWalletNotificationGapAutoFee
        ShieldWalletNotificationGapExplicitFee
        ShieldedAuthRelayLifecycle
        ShieldedDaemonRestartEquivalence
        ShieldedEpochResetBoundary
        ShieldedEpochResetStateless
        ShieldedMigrationDaemonMarker
        ShieldedNullifierCrashBoundary
        ShieldedOutgoingRecoveryLifecycle
        ShieldedOutputsRpcFeed
        ShieldedPromotionBoundary
        ShieldedReorgDisconnectRestartEquivalence
        ShieldedReorgSecondRestartInvalidityEquivalence
        ShieldedRootMultinodeDeepReorg
        ShieldedRpcShieldEndToEnd
        ShieldedRpcTransferAddressedDetectEndToEnd
        ShieldedRpcTransferAddressedEndToEnd
        ShieldedRpcTransferEndToEnd
        ShieldedRpcTransferMultiEndToEnd
        ShieldedRpcUnshieldEndToEnd
        ShieldedTipPersistRestartEquivalence
        ShieldedWalletRejectRollback
        SixtySecondShieldedLifecycle
        SnapshotBindingMutations
        SnapshotNullifierRestart
        StatefulSnapshotRestart)
        if(TEST ${name})
            get_test_property(${name} ENVIRONMENT test_env)
            string(REPLACE "DINEROD=$<TARGET_FILE:dinerod>" "DINEROD=${PRE_ORCHARD_DINEROD}" test_env "${test_env}")
            set_tests_properties(${name} PROPERTIES ENVIRONMENT "${test_env}")
        endif()
    endforeach()
endif()
