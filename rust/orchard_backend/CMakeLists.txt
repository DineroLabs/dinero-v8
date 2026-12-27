cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(dinero_orchard_backend LANGUAGES C CXX)
  include(CTest)
  if(NOT "$ENV{DINERO_SHIELDED_QUALIFICATION}" STREQUAL "1")
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    execute_process(
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../owned_sources/materialize.py"
      WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../.."
      RESULT_VARIABLE DINERO_OWNED_RUST_RESULT
      ERROR_VARIABLE DINERO_OWNED_RUST_ERROR)
    if(NOT DINERO_OWNED_RUST_RESULT EQUAL 0)
      message(FATAL_ERROR "Dinero-owned Rust source verification failed: ${DINERO_OWNED_RUST_ERROR}")
    endif()
  endif()
endif()
if(NOT TARGET secp256k1)
  # Use the repository-pinned library, never a system secp256k1 substitute.
  set(SECP256K1_DISABLE_SHARED ON CACHE BOOL "" FORCE)
  set(SECP256K1_ENABLE_MODULE_EXTRAKEYS ON CACHE BOOL "" FORCE)
  set(SECP256K1_ENABLE_MODULE_SCHNORRSIG ON CACHE BOOL "" FORCE)
  foreach(feature ECDH RECOVERY ELLSWIFT GENERATOR RANGEPROOF SURJECTIONPROOF WHITELIST MUSIG ECDSA_ADAPTOR ECDSA_S2C BPPP)
    set(SECP256K1_ENABLE_MODULE_${feature} OFF CACHE BOOL "" FORCE)
  endforeach()
  foreach(kind BENCHMARK TESTS EXHAUSTIVE_TESTS CTIME_TESTS EXAMPLES)
    set(SECP256K1_BUILD_${kind} OFF CACHE BOOL "" FORCE)
  endforeach()
  add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/secp256k1-zkp" "secp256k1")
endif()
# Native Windows release builds use the same checked MSVC bridge as qualification.
# Selecting a build mode does not qualify an artifact or activate consensus.
option(DINERO_ORCHARD_WINDOWS_RELEASE "Build Orchard for production native x64 MSVC packages" OFF)
option(DINERO_ORCHARD_WINDOWS_QUALIFICATION "Allow isolated native x64 MSVC Orchard qualification" OFF)
option(DINERO_ORCHARD_MOBILE_QUALIFICATION "Allow explicit Apple/Android Orchard SDK qualification (not release approval)" OFF)
include("${CMAKE_CURRENT_SOURCE_DIR}/NativeRustPlatform.cmake")
dinero_orchard_native_platform(ORCHARD_RUST_TARGET ORCHARD_ARCHIVE_NAME)
# file(STRINGS) inputs must also invalidate an existing configured build.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/rust-toolchain.toml"
  "${CMAKE_CURRENT_SOURCE_DIR}/../../include/consensus/tx_validation.h")
find_program(ORCHARD_CARGO cargo HINTS "$ENV{HOME}/.cargo/bin" REQUIRED)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/rust-toolchain.toml" ORCHARD_TOOLCHAIN_LINE REGEX "^channel =")
string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" ORCHARD_RUST_TOOLCHAIN "${ORCHARD_TOOLCHAIN_LINE}")
if(NOT ORCHARD_RUST_TOOLCHAIN)
  message(FATAL_ERROR "Missing pinned Orchard Rust toolchain")
endif()
include("${CMAKE_CURRENT_SOURCE_DIR}/OrchardRustInputs.cmake")
set(ORCHARD_TARGET_DIR "${CMAKE_CURRENT_BINARY_DIR}/cargo")
set(ORCHARD_MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/Cargo.toml")
set(FORK_CARGO_ENV "")
if(DINERO_SHIELDED_POOL)
  set(FORK_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../shielded_fork")
  # The published registry inside the bundle that the release commits.
  # prepare.py checks its hash before it reads anything from it.
  set(FORK_BUNDLE "${CMAKE_CURRENT_SOURCE_DIR}/../owned_sources/dinero-shielded-stack.tar")
  set(FORK_ARCHIVE "${CMAKE_CURRENT_BINARY_DIR}/shielded-sources/dinero-rust-sources.tar.gz")
  file(ARCHIVE_EXTRACT INPUT "${FORK_BUNDLE}" DESTINATION "${CMAKE_CURRENT_BINARY_DIR}/shielded-sources"
    PATTERNS dinero-rust-sources.tar.gz)
  set(ORCHARD_MANIFEST "${FORK_ROOT}/Cargo.toml")
  string(REPLACE "dinero_orchard_backend" "dinero_shielded_fork" ORCHARD_ARCHIVE_NAME "${ORCHARD_ARCHIVE_NAME}")
  set(FORK_CARGO_ENV "CARGO_HOME=${FORK_ROOT}/build/cargo-home" "CARGO_NET_OFFLINE=true")
  find_package(Python3 3.12 REQUIRED COMPONENTS Interpreter)
  set(FORK_PREPARE "${Python3_EXECUTABLE}" "${FORK_ROOT}/prepare.py" "${FORK_ARCHIVE}" --if-current)
  set(FORK_STAMP "${CMAKE_CURRENT_BINARY_DIR}/private-domains.ready")
  add_custom_command(OUTPUT "${FORK_STAMP}"
    COMMAND ${FORK_PREPARE}
    COMMAND "${CMAKE_COMMAND}" -E touch "${FORK_STAMP}"
    DEPENDS "${FORK_BUNDLE}" "${FORK_ROOT}/prepare.py" "${FORK_ROOT}/modifications.json" "${FORK_ROOT}/domains.txt"
      "${FORK_ROOT}/window-hints.txt" "${FORK_ROOT}/params/src/main.rs" "${FORK_ROOT}/params/Cargo.toml" "${FORK_ROOT}/params/Cargo.lock"
    VERBATIM)
  file(GLOB FORK_SOURCES CONFIGURE_DEPENDS "${FORK_ROOT}/src/*.rs")
  list(APPEND ORCHARD_RUST_INPUTS "${FORK_STAMP}" "${FORK_ROOT}/Cargo.lock" "${ORCHARD_MANIFEST}" ${FORK_SOURCES})
endif()
if(WIN32)
  find_program(ORCHARD_RUSTC rustc HINTS "$ENV{USERPROFILE}/.cargo/bin" REQUIRED)
  execute_process(COMMAND "${ORCHARD_RUSTC}" "+${ORCHARD_RUST_TOOLCHAIN}" -vV
    RESULT_VARIABLE ORCHARD_RUST_HOST_RESULT OUTPUT_VARIABLE ORCHARD_RUST_HOST_INFO)
  if(NOT ORCHARD_RUST_HOST_RESULT EQUAL 0 OR
     NOT ORCHARD_RUST_HOST_INFO MATCHES "host: x86_64-pc-windows-msvc[\r\n]")
    message(FATAL_ERROR "Orchard qualification requires the pinned native x64 MSVC Rust toolchain")
  endif()
  set(ORCHARD_CARGO_TEST_TARGET --target "${ORCHARD_RUST_TARGET}")
  set(ORCHARD_ARCHIVE "${ORCHARD_TARGET_DIR}/${ORCHARD_RUST_TARGET}/release/${ORCHARD_ARCHIVE_NAME}")
  set(ORCHARD_NATIVE_LINK_RESPONSE "${CMAKE_CURRENT_BINARY_DIR}/orchard-native-libraries.rsp")
  if(DINERO_SHIELDED_POOL)
    # The library report below compiles the crate while configuring.
    execute_process(COMMAND ${FORK_PREPARE} RESULT_VARIABLE FORK_PREPARE_RESULT)
    if(NOT FORK_PREPARE_RESULT EQUAL 0)
      message(FATAL_ERROR "Option B sources could not be prepared")
    endif()
  endif()
  # Visual Studio does not expand an @response file supplied through a target's
  # linker properties. Obtain rustc's checked native-library report while
  # configuring, then give the actual libraries to CMake's link graph.
  execute_process(COMMAND ${CMAKE_COMMAND} -E env ${FORK_CARGO_ENV} ${CMAKE_COMMAND}
      "-DCARGO=${ORCHARD_CARGO}" "-DRUST_TOOLCHAIN=${ORCHARD_RUST_TOOLCHAIN}"
      "-DMANIFEST=${ORCHARD_MANIFEST}" "-DTARGET_DIR=${ORCHARD_TARGET_DIR}"
      "-DARCHIVE=${ORCHARD_ARCHIVE}" "-DLINK_RESPONSE=${ORCHARD_NATIVE_LINK_RESPONSE}"
      "-DBUILD_CONFIG=Release" -P "${CMAKE_CURRENT_SOURCE_DIR}/BuildMsvcRust.cmake"
    RESULT_VARIABLE ORCHARD_NATIVE_REPORT_RESULT)
  if(NOT ORCHARD_NATIVE_REPORT_RESULT EQUAL 0 OR
     NOT EXISTS "${ORCHARD_NATIVE_LINK_RESPONSE}")
    message(FATAL_ERROR "Orchard MSVC native-library report failed")
  endif()
  file(STRINGS "${ORCHARD_NATIVE_LINK_RESPONSE}" ORCHARD_NATIVE_LIBRARIES)
  if(NOT ORCHARD_NATIVE_LIBRARIES)
    message(FATAL_ERROR "Orchard MSVC native-library report is empty")
  endif()
  add_custom_command(OUTPUT "${ORCHARD_ARCHIVE}" "${ORCHARD_NATIVE_LINK_RESPONSE}"
    COMMAND ${CMAKE_COMMAND} -E env ${FORK_CARGO_ENV} ${CMAKE_COMMAND}
      "-DCARGO=${ORCHARD_CARGO}" "-DRUST_TOOLCHAIN=${ORCHARD_RUST_TOOLCHAIN}"
      "-DMANIFEST=${ORCHARD_MANIFEST}" "-DTARGET_DIR=${ORCHARD_TARGET_DIR}"
      "-DARCHIVE=${ORCHARD_ARCHIVE}" "-DLINK_RESPONSE=${ORCHARD_NATIVE_LINK_RESPONSE}"
      "-DBUILD_CONFIG=$<CONFIG>" -P "${CMAKE_CURRENT_SOURCE_DIR}/BuildMsvcRust.cmake"
    DEPENDS ${ORCHARD_RUST_INPUTS} Cargo.toml Cargo.lock rust-toolchain.toml src/lib.rs src/frontier.rs src/wallet.rs
      src/wallet_prover.rs src/wallet_note.rs src/wallet_witness.rs include/orchard_backend_ffi.h
      tests/fixtures/candidate-spend.bundle tests/fixtures/candidate-spend.digest tests/fixtures/candidate-spend.effect
      NativeRustPlatform.cmake BuildMsvcRust.cmake MsvcRustNativeLibraries.cmake
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" VERBATIM)
else()
  set(ORCHARD_CARGO_ENV RAYON_NUM_THREADS=2)
  set(ORCHARD_CARGO_TARGET_ARGS "")
  if(ORCHARD_RUST_TARGET)
    set(ORCHARD_CARGO_TARGET_ARGS --target "${ORCHARD_RUST_TARGET}")
    set(ORCHARD_ARCHIVE "${ORCHARD_TARGET_DIR}/${ORCHARD_RUST_TARGET}/release/${ORCHARD_ARCHIVE_NAME}")
    string(TOUPPER "${ORCHARD_RUST_TARGET}" ORCHARD_TARGET_ENV)
    string(REPLACE "-" "_" ORCHARD_TARGET_ENV "${ORCHARD_TARGET_ENV}")
    # Scope flags to the target, never host proc macros/build scripts.
    if(ANDROID)
      list(APPEND ORCHARD_CARGO_ENV
        "CARGO_TARGET_${ORCHARD_TARGET_ENV}_LINKER=${CMAKE_C_COMPILER}"
        "CC_${ORCHARD_RUST_TARGET}=${CMAKE_C_COMPILER}"
        "AR_${ORCHARD_RUST_TARGET}=${CMAKE_AR}"
        "CFLAGS_${ORCHARD_RUST_TARGET}=--target=${CMAKE_C_COMPILER_TARGET} --sysroot=${CMAKE_SYSROOT}")
      list(APPEND ORCHARD_CARGO_ENV
        "CARGO_TARGET_${ORCHARD_TARGET_ENV}_RUSTFLAGS=-C link-arg=--target=${CMAKE_C_COMPILER_TARGET} -C link-arg=--sysroot=${CMAKE_SYSROOT}")
    elseif(APPLE)
      if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
        if(IOS_PLATFORM STREQUAL "SIMULATOR")
          set(ORCHARD_MIN_FLAG "-mios-simulator-version-min=${CMAKE_OSX_DEPLOYMENT_TARGET}")
        else()
          set(ORCHARD_MIN_FLAG "-miphoneos-version-min=${CMAKE_OSX_DEPLOYMENT_TARGET}")
        endif()
      else()
        set(ORCHARD_MIN_FLAG "-mmacosx-version-min=${CMAKE_OSX_DEPLOYMENT_TARGET}")
      endif()
      list(APPEND ORCHARD_CARGO_ENV
        "CARGO_TARGET_${ORCHARD_TARGET_ENV}_RUSTFLAGS=-C link-arg=${ORCHARD_MIN_FLAG}"
        "CFLAGS_${ORCHARD_RUST_TARGET}=${ORCHARD_MIN_FLAG}")
    endif()
  else()
    set(ORCHARD_ARCHIVE "${ORCHARD_TARGET_DIR}/release/${ORCHARD_ARCHIVE_NAME}")
  endif()
  if(DINERO_SHIELDED_POOL)
    list(APPEND ORCHARD_CARGO_ENV ${FORK_CARGO_ENV})
  endif()
add_custom_command(OUTPUT "${ORCHARD_ARCHIVE}"
  COMMAND ${CMAKE_COMMAND} -E env ${ORCHARD_CARGO_ENV}
    ${ORCHARD_CARGO} +${ORCHARD_RUST_TOOLCHAIN} build --locked --release --jobs 2
    ${ORCHARD_CARGO_TARGET_ARGS}
    --manifest-path "${ORCHARD_MANIFEST}"
    --target-dir "${ORCHARD_TARGET_DIR}"
  DEPENDS ${ORCHARD_RUST_INPUTS} Cargo.toml Cargo.lock rust-toolchain.toml src/lib.rs src/frontier.rs src/wallet.rs src/wallet_prover.rs src/wallet_note.rs src/wallet_witness.rs
    include/orchard_backend_ffi.h tests/fixtures/candidate-spend.bundle
    tests/fixtures/candidate-spend.digest tests/fixtures/candidate-spend.effect
  WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" VERBATIM)
endif()
add_custom_target(dinero_orchard_rust_build DEPENDS "${ORCHARD_ARCHIVE}" ${ORCHARD_NATIVE_LINK_RESPONSE})
add_library(dinero_orchard_rust STATIC IMPORTED)
set_target_properties(dinero_orchard_rust PROPERTIES IMPORTED_LOCATION "${ORCHARD_ARCHIVE}")
add_dependencies(dinero_orchard_rust dinero_orchard_rust_build)
if(WIN32)
  # Preserve rustc's reported order and duplicates for every consumer.
  foreach(ORCHARD_NATIVE_LIBRARY IN LISTS ORCHARD_NATIVE_LIBRARIES)
    if(ORCHARD_NATIVE_LIBRARY STREQUAL "/defaultlib:msvcrt")
      target_link_options(dinero_orchard_rust INTERFACE "${ORCHARD_NATIVE_LIBRARY}")
    else()
      target_link_libraries(dinero_orchard_rust INTERFACE "${ORCHARD_NATIVE_LIBRARY}")
    endif()
  endforeach()
endif()
# The report calls the linked Rust protocol descriptor, not a cache-only claim.
if(TARGET dinerod)
  target_compile_definitions(dinerod PRIVATE DINERO_HAS_ORCHARD_BUILD_INFO=1)
  target_include_directories(dinerod PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_link_libraries(dinerod PRIVATE dinero_orchard_rust)
endif()
add_library(dinero_orchard_backend STATIC orchard_backend.cpp orchard_fork.cpp orchard_signing.cpp orchard_transaction.cpp orchard_wallet.cpp orchard_wallet_bytes.cpp)
target_include_directories(dinero_orchard_backend PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../shielded_fork/include")
target_compile_features(dinero_orchard_backend PUBLIC cxx_std_20)
target_include_directories(dinero_orchard_backend PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../include")
find_package(Threads REQUIRED)
if(NOT TARGET OpenSSL::Crypto)
  find_package(OpenSSL REQUIRED COMPONENTS Crypto)
endif()
target_link_libraries(dinero_orchard_backend PUBLIC dinero_orchard_rust OpenSSL::Crypto Threads::Threads ${CMAKE_DL_LIBS})
if(APPLE)
  target_link_libraries(dinero_orchard_backend PUBLIC "-framework Security" "-framework CoreFoundation")
elseif(UNIX)
  target_link_libraries(dinero_orchard_backend PUBLIC m)
endif()
add_library(dinero_orchard_wallet_storage STATIC orchard_wallet_storage.cpp)
if(TARGET sqlite3)
  # The root release build already owns the bundled amalgamation. Do not let
  # FindSQLite3 inject the builder's libsqlite3.so into the daemon package.
  target_link_libraries(dinero_orchard_wallet_storage PUBLIC dinero_orchard_backend sqlite3)
elseif(DINERO_USE_VENDORED_DEPS)
  message(FATAL_ERROR "vendored Orchard build requires the bundled sqlite3 target")
else()
  find_package(SQLite3 REQUIRED)
  target_link_libraries(dinero_orchard_wallet_storage PUBLIC dinero_orchard_backend SQLite::SQLite3)
endif()
option(DINERO_ORCHARD_BUILD_TESTS "Build Orchard component qualification tests" ON)

# Typed host reader: Orchard never becomes an ordinary Transaction. The root
# build uses the real consensus-core primitives. Standalone qualification builds
# those exact source files, not a second parser or mock implementation.
set(ORCHARD_HOST_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
add_library(dinero_transaction_reader STATIC
  "${ORCHARD_HOST_ROOT}/src/primitives/transaction_reader.cpp"
  "${ORCHARD_HOST_ROOT}/src/consensus/orchard_coin_snapshot.cpp")
target_include_directories(dinero_transaction_reader PUBLIC "${ORCHARD_HOST_ROOT}/include")
target_link_libraries(dinero_transaction_reader PUBLIC dinero_orchard_backend)
# The swap watcher reads whole blocks, also those with private payments.
if(TARGET dinero_wallet)
  set_property(SOURCE "${ORCHARD_HOST_ROOT}/src/wallet/swap/din_watcher.cpp"
    DIRECTORY "${ORCHARD_HOST_ROOT}/src/wallet" APPEND PROPERTY COMPILE_DEFINITIONS DINERO_HAS_ORCHARD_SWAP_READER=1)
  target_link_libraries(dinero_wallet PUBLIC dinero_transaction_reader)
  # So does every program that compiles the watcher itself, the watchtower first.
  get_property(swap_programs DIRECTORY "${ORCHARD_HOST_ROOT}" PROPERTY BUILDSYSTEM_TARGETS)
  foreach(program IN LISTS swap_programs)
    get_target_property(kind ${program} TYPE)
    if(NOT kind STREQUAL "EXECUTABLE")
      continue()
    endif()
    get_target_property(sources ${program} SOURCES)
    if(sources MATCHES "wallet/swap/din_watcher\\.cpp")
      target_compile_definitions(${program} PRIVATE DINERO_HAS_ORCHARD_SWAP_READER=1)
      target_link_libraries(${program} PRIVATE dinero_transaction_reader)
    endif()
  endforeach()
endif()
if(TARGET test_swap_din_watcher)
  target_compile_definitions(test_swap_din_watcher PRIVATE
    ORCHARD_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
endif()
add_library(dinero_orchard_mempool_body STATIC
  "${ORCHARD_HOST_ROOT}/src/daemon/orchard_mempool_transaction.cpp")
target_link_libraries(dinero_orchard_mempool_body PUBLIC dinero_transaction_reader)
if(TARGET dinero_mempool)
  target_link_libraries(dinero_mempool PUBLIC dinero_orchard_mempool_body)
endif()
if(TARGET dinero_core)
  target_link_libraries(dinero_core PUBLIC dinero_orchard_mempool_body)
  set_property(SOURCE "${ORCHARD_HOST_ROOT}/src/daemon/relay_transaction_reader.cpp"
    DIRECTORY "${ORCHARD_HOST_ROOT}" APPEND PROPERTY COMPILE_DEFINITIONS DINERO_HAS_ORCHARD_RELAY_READER=1)
endif()
if(TARGET dinero_consensus_core)
  target_link_libraries(dinero_transaction_reader PUBLIC dinero_consensus_core)
else()
  add_library(orchard_historical_codec STATIC
    "${ORCHARD_HOST_ROOT}/src/primitives/transaction.cpp"
    "${ORCHARD_HOST_ROOT}/src/primitives/transaction_serializer.cpp"
    "${ORCHARD_HOST_ROOT}/src/primitives/uint256.cpp"
    "${ORCHARD_HOST_ROOT}/src/crypto/sha256.cpp")
  target_compile_features(orchard_historical_codec PUBLIC cxx_std_20)
  target_include_directories(orchard_historical_codec PUBLIC "${ORCHARD_HOST_ROOT}/include")
  target_link_libraries(dinero_transaction_reader PUBLIC orchard_historical_codec)
endif()
add_library(dinero_orchard_transparent STATIC
  "${ORCHARD_HOST_ROOT}/src/consensus/orchard_transparent.cpp"
  "${ORCHARD_HOST_ROOT}/src/consensus/orchard_authorization.cpp"
  "${ORCHARD_HOST_ROOT}/src/consensus/orchard_state_transition.cpp")
target_link_libraries(dinero_orchard_transparent PUBLIC dinero_transaction_reader secp256k1)
# Storage integration links the real ChainDB only in the repository build.
# Keeping this separate avoids making the historical database depend on Rust.
if(TARGET dinero_chainstate)
  add_library(dinero_orchard_block_reader STATIC
    "${ORCHARD_HOST_ROOT}/src/primitives/orchard_block_reader.cpp")
  target_link_libraries(dinero_orchard_block_reader PUBLIC dinero_transaction_reader dinero_consensus)
  # The real scheduler compiles typed readers only with their actual library.
  # Standalone scheduler fixtures use the same source and need the same edge.
  set_property(SOURCE "${ORCHARD_HOST_ROOT}/src/consensus/block_download_scheduler.cpp"
    DIRECTORY "${ORCHARD_HOST_ROOT}" APPEND PROPERTY COMPILE_DEFINITIONS DINERO_HAS_ORCHARD_DOWNLOAD_READER=1)
  foreach(scheduler_target test_block_download_scheduler test_block_download_scheduler_restart_bootstrap test_block_download_slow_peer)
    if(TARGET ${scheduler_target})
      target_link_libraries(${scheduler_target} PRIVATE dinero_orchard_block_reader)
    endif()
  endforeach()

  add_library(dinero_orchard_operation_queue STATIC "${ORCHARD_HOST_ROOT}/src/wallet/orchard_operation_queue.cpp")
  target_link_libraries(dinero_orchard_operation_queue PUBLIC dinero_orchard_transparent dinero_orchard_wallet_storage)
  add_library(dinero_orchard_proof_jobs STATIC "${ORCHARD_HOST_ROOT}/src/wallet/orchard_proof_jobs.cpp")
  target_link_libraries(dinero_orchard_proof_jobs PUBLIC dinero_orchard_operation_queue Threads::Threads)
  if(TARGET dinero_core)
    target_link_libraries(dinero_core PUBLIC dinero_orchard_proof_jobs)
    set_property(SOURCE "${ORCHARD_HOST_ROOT}/src/daemon/services/wallet_service.cpp"
      DIRECTORY "${ORCHARD_HOST_ROOT}" APPEND PROPERTY COMPILE_DEFINITIONS DINERO_HAS_ORCHARD_PROOF_HOST=1)
  endif()
  add_library(dinero_orchard_wallet_scan STATIC "${ORCHARD_HOST_ROOT}/src/wallet/orchard_scan_state.cpp")
  target_link_libraries(dinero_orchard_wallet_scan PUBLIC dinero_orchard_block_reader dinero_orchard_transparent dinero_orchard_wallet_storage)
  # Metadata decoding needs authenticated operation bodies, not daemon/service
  # or scan restoration. Ordinary reservation readers can link this boundary.
  add_library(dinero_orchard_account_metadata STATIC "${ORCHARD_HOST_ROOT}/src/wallet/orchard_account_metadata.cpp")
  target_link_libraries(dinero_orchard_account_metadata PUBLIC dinero_orchard_operation_queue)
  add_library(dinero_orchard_wallet_account STATIC "${ORCHARD_HOST_ROOT}/src/wallet/orchard_account_state.cpp")
  target_link_libraries(dinero_orchard_wallet_account PUBLIC dinero_orchard_wallet_scan dinero_orchard_account_metadata)
  add_library(dinero_orchard_header STATIC "${ORCHARD_HOST_ROOT}/src/consensus/orchard_header.cpp")
  # Task 6.3 follow-up (owner 2026-11-07): the pure block-context function is
  # its own small consensus-side library, so wallet delivery code can name it
  # without the node-coupled header-validation library.
  add_library(dinero_orchard_block_context STATIC
    "${ORCHARD_HOST_ROOT}/src/consensus/orchard_block_context.cpp")
  target_include_directories(dinero_orchard_block_context PRIVATE "${ORCHARD_HOST_ROOT}/src")
  # orchard_header.h's include closure needs the backend/transparent headers.
  target_link_libraries(dinero_orchard_block_context PUBLIC dinero_orchard_transparent dinero_consensus)
  target_link_libraries(dinero_orchard_header PUBLIC dinero_orchard_transparent dinero_consensus dinero_orchard_block_context)
  add_library(dinero_orchard_runtime_reader STATIC
    "${ORCHARD_HOST_ROOT}/src/daemon/runtime_reorg_store.cpp")
  if(TARGET dinero_core)
    # The shared reader lives in core for historical ON/OFF callers. Enable
    # its typed Orchard branch only with this real backend dependency.
    set_property(SOURCE "${ORCHARD_HOST_ROOT}/src/daemon/runtime_block_reader.cpp"
      DIRECTORY "${ORCHARD_HOST_ROOT}" APPEND PROPERTY COMPILE_DEFINITIONS DINERO_HAS_ORCHARD_RUNTIME_BLOCK_BODY=1)
  else()
    target_sources(dinero_orchard_runtime_reader PRIVATE "${ORCHARD_HOST_ROOT}/src/daemon/runtime_block_reader.cpp")
    target_compile_definitions(dinero_orchard_runtime_reader PRIVATE DINERO_HAS_ORCHARD_RUNTIME_BLOCK_BODY=1)
  endif()
  target_link_libraries(dinero_orchard_runtime_reader PUBLIC dinero_orchard_block_reader dinero_orchard_header dinero_chainstate)
  if(TARGET dinero_core)
    target_link_libraries(dinero_core PUBLIC dinero_orchard_runtime_reader)
    set_property(SOURCE "${ORCHARD_HOST_ROOT}/src/daemon/runtime_delivery_worker.cpp"
      DIRECTORY "${ORCHARD_HOST_ROOT}" APPEND PROPERTY COMPILE_DEFINITIONS DINERO_HAS_ORCHARD_RUNTIME_READER=1)
    set_property(SOURCE "${ORCHARD_HOST_ROOT}/src/daemon/services/chainstate_service.cpp"
      DIRECTORY "${ORCHARD_HOST_ROOT}" APPEND PROPERTY COMPILE_DEFINITIONS DINERO_HAS_ORCHARD_RUNTIME_READER=1)
    # The backend-OFF fallback shares CapturePoolCoinsUnderLock with the real
    # chainstate writer. Suppress that fallback only when this real owner is
    # linked into core.
    set_property(SOURCE "${ORCHARD_HOST_ROOT}/src/daemon/orchard_compact_unavailable.cpp"
      DIRECTORY "${ORCHARD_HOST_ROOT}" APPEND PROPERTY COMPILE_DEFINITIONS DINERO_HAS_ORCHARD_RUNTIME_READER=1)
    # These source-local branches install the actual provider and exercise it
    # through the daemon fixture. The definition is absent with backend OFF.
    set_property(SOURCE "${ORCHARD_HOST_ROOT}/src/daemon/daemon_app.cpp"
      DIRECTORY "${ORCHARD_HOST_ROOT}" "${ORCHARD_HOST_ROOT}/src/daemon" APPEND PROPERTY COMPILE_DEFINITIONS DINERO_HAS_ORCHARD_RUNTIME_READER=1)
    if(TARGET test_daemon_service_release)
      set_property(SOURCE "${ORCHARD_HOST_ROOT}/tests/daemon/test_daemon_service_release.cpp"
        DIRECTORY "${ORCHARD_HOST_ROOT}" APPEND PROPERTY COMPILE_DEFINITIONS DINERO_HAS_ORCHARD_RUNTIME_READER=1)
    endif()
    if(TARGET test_orchard_wallet_cycle_daemon)
      set_property(SOURCE "${ORCHARD_HOST_ROOT}/tests/daemon/orchard_wallet_cycle_daemon.cpp"
        DIRECTORY "${ORCHARD_HOST_ROOT}" APPEND PROPERTY COMPILE_DEFINITIONS DINERO_HAS_ORCHARD_RUNTIME_READER=1)
    endif()
    # Advertise Orchard only with the real typed relay/download/runtime graph.
    # Backend-OFF builds and standalone P2PManager fixtures make no such claim.
    set_property(SOURCE "${ORCHARD_HOST_ROOT}/src/daemon/services/p2p_service.cpp"
      DIRECTORY "${ORCHARD_HOST_ROOT}" APPEND PROPERTY COMPILE_DEFINITIONS DINERO_HAS_ORCHARD_P2P=1)
  endif()
  add_library(dinero_orchard_block_coins STATIC
    "${ORCHARD_HOST_ROOT}/src/consensus/orchard_block_coins.cpp"
    "${ORCHARD_HOST_ROOT}/src/consensus/orchard_resources.cpp"
    "${ORCHARD_HOST_ROOT}/src/consensus/orchard_block_filter.cpp"
    "${ORCHARD_HOST_ROOT}/src/consensus/orchard_forest_transition.cpp")
  target_link_libraries(dinero_orchard_block_coins PUBLIC dinero_orchard_block_reader dinero_orchard_transparent)
  add_library(dinero_orchard_state_root STATIC
    "${ORCHARD_HOST_ROOT}/src/consensus/orchard_state_root.cpp")
  target_link_libraries(dinero_orchard_state_root PUBLIC dinero_orchard_backend dinero_crypto dinero_consensus_core)
  target_include_directories(dinero_orchard_state_root PUBLIC "${ORCHARD_HOST_ROOT}/include")
  add_library(dinero_orchard_legacy_accounting STATIC "${ORCHARD_HOST_ROOT}/src/consensus/orchard_legacy_accounting.cpp")
  target_link_libraries(dinero_orchard_legacy_accounting PUBLIC dinero_orchard_transparent dinero_chainstate dinero_consensus)
  add_library(dinero_orchard_block_staging STATIC
    "${ORCHARD_HOST_ROOT}/src/consensus/orchard_block_staging.cpp"
    "${ORCHARD_HOST_ROOT}/src/consensus/state_commitment.cpp")
  target_link_libraries(dinero_orchard_block_staging PUBLIC dinero_orchard_transparent dinero_chainstate dinero_orchard_block_reader dinero_orchard_block_coins dinero_orchard_state_root dinero_shielded dinero_orchard_legacy_accounting)
  target_include_directories(dinero_orchard_block_staging PRIVATE "${ORCHARD_HOST_ROOT}/src")
  # Light v2 read-only state points and range pages (served, never trusted).
  add_library(dinero_orchard_light_reads STATIC "${ORCHARD_HOST_ROOT}/src/daemon/orchard_light_reads.cpp")
  target_link_libraries(dinero_orchard_light_reads PUBLIC dinero_orchard_runtime_reader
    dinero_orchard_block_staging dinero_orchard_state_root dinero_chainstate)
  if(TARGET dinero_core)
    target_link_libraries(dinero_core PUBLIC dinero_orchard_light_reads)
  endif()
  add_library(dinero_orchard_chainstate_write STATIC "${ORCHARD_HOST_ROOT}/src/daemon/orchard_chainstate_write.cpp")
  add_library(dinero_orchard_reindex STATIC
    "${ORCHARD_HOST_ROOT}/src/daemon/orchard_reindex.cpp"
    "${ORCHARD_HOST_ROOT}/src/storage/shielded_migration.cpp")
  target_include_directories(dinero_orchard_reindex PRIVATE "${ORCHARD_HOST_ROOT}/src")
  target_link_libraries(dinero_orchard_reindex PUBLIC dinero_orchard_chainstate_write dinero_orchard_header dinero_shielded)
  if(TARGET dinero_core)
    target_link_libraries(dinero_core PUBLIC dinero_orchard_reindex)
  endif()
  target_link_libraries(dinero_orchard_chainstate_write PUBLIC dinero_orchard_block_staging)
  if(TARGET dinero_core)
    # These writers use the real core replay, header and reindex owners. Record
    # the backward archive edges so CMake rescans the static component on GNU
    # linkers, even for small fixtures that first enter through genesis/storage.
    target_link_libraries(dinero_orchard_chainstate_write PRIVATE dinero_core)
    target_link_libraries(dinero_orchard_reindex PRIVATE dinero_core)
    # The removed core edge had also been supplying the RocksDB include dirs
    # transitively; the lib's headers (pow_context -> archival_block_reader ->
    # chain_db.h) still need the DECLARATIONS, so declare the include dir
    # directly (6.1a pattern), with no link.
    target_include_directories(dinero_orchard_header BEFORE PRIVATE
      "${ORCHARD_HOST_ROOT}/third_party/rocksdb/include")
    # dinero_orchard_header's PRIVATE dinero_core edge removed 2026-11-08:
    # after the SelectedOrchardBlockContext extraction its objects need zero
    # core symbols (nm audit), and the edge dragged dinero_core into every
    # header-test closure on GNU ld.
  endif()
  add_library(dinero_orchard_snapshot STATIC
    "${ORCHARD_HOST_ROOT}/src/consensus/orchard_snapshot_catalog.cpp"
    "${ORCHARD_HOST_ROOT}/src/consensus/orchard_snapshot.cpp"
    "${ORCHARD_HOST_ROOT}/src/consensus/orchard_snapshot_file.cpp"
    "${ORCHARD_HOST_ROOT}/src/consensus/utxo_set_digest.cpp"
    "${ORCHARD_HOST_ROOT}/src/consensus/snapshot_binding.cpp")
  target_link_libraries(dinero_orchard_snapshot PUBLIC dinero_orchard_block_staging dinero_consensus sqlite3)
  add_library(dinero_orchard_snapshot_store STATIC
    "${ORCHARD_HOST_ROOT}/src/daemon/orchard_snapshot_store.cpp")
  target_link_libraries(dinero_orchard_snapshot_store PUBLIC dinero_orchard_snapshot dinero_orchard_chainstate_write dinero_orchard_header)
  option(DINERO_ORCHARD_MEMORY_BENCHMARK "Build the synthetic v6 capacity benchmark (not chain qualification)" OFF)
  if(DINERO_ORCHARD_MEMORY_BENCHMARK)
    add_executable(orchard_snapshot_memory
      "${ORCHARD_HOST_ROOT}/tests/mobile/orchard_snapshot_memory.cpp"
      "${ORCHARD_HOST_ROOT}/src/common/logger.cpp")
    target_link_libraries(orchard_snapshot_memory PRIVATE dinero_orchard_snapshot)
    set_target_properties(orchard_snapshot_memory PROPERTIES MACOSX_BUNDLE FALSE)
    if(NOT CMAKE_CROSSCOMPILING)
      add_test(NAME OrchardSnapshotMemorySmoke
        COMMAND python3 "${ORCHARD_HOST_ROOT}/tests/mobile/run_orchard_snapshot_memory.py"
          --binary $<TARGET_FILE:orchard_snapshot_memory> --counts 1000 --max-rss-mib 512)
      set_tests_properties(OrchardSnapshotMemorySmoke PROPERTIES TIMEOUT 120 LABELS "mobile;orchard;snapshot;memory")
      add_test(NAME NodeCoreMobilePackagingContracts
        COMMAND python3 "${ORCHARD_HOST_ROOT}/scripts/ci/test_nodecore_mobile_packaging.py")
      set_tests_properties(NodeCoreMobilePackagingContracts PROPERTIES TIMEOUT 60 LABELS "mobile;nodecore;packaging")
    endif()
  endif()
  if(TARGET dinero_core)
    target_link_libraries(dinero_core PUBLIC dinero_orchard_snapshot_store)
  endif()
  add_library(dinero_orchard_account_replay STATIC "${ORCHARD_HOST_ROOT}/src/wallet/runtime_account_replay.cpp")
  # Task 6.3: account_replay needs only SelectedOrchardBlockContext from the
  # header library (nm audit); the chainstate_write edge is gone. The
  # header->staging->chainstate reach that remains is the queued owner
  # decision (task-6.3-owner-decision-orchard-header.md).
  target_link_libraries(dinero_orchard_account_replay PUBLIC dinero_orchard_block_context dinero_orchard_wallet_account)
  target_link_libraries(dinero_orchard_runtime_reader PUBLIC dinero_orchard_chainstate_write)
  add_library(dinero_orchard_index_delivery STATIC
    "${ORCHARD_HOST_ROOT}/src/wallet/runtime_index_delivery.cpp"
    "${ORCHARD_HOST_ROOT}/src/wallet/recovery_tail_effects.cpp"
    "${ORCHARD_HOST_ROOT}/src/wallet/runtime_wallet_index_delivery.cpp"
    "${ORCHARD_HOST_ROOT}/src/wallet/runtime_wallet_recovery.cpp"
    "${ORCHARD_HOST_ROOT}/src/wallet/orchard_account_delivery.cpp")
  if(DINERO_SHIELDED_POOL)
    target_sources(dinero_orchard_index_delivery PRIVATE "${ORCHARD_HOST_ROOT}/src/wallet/dinero_private_wallet.cpp")
  endif()
  target_include_directories(dinero_orchard_index_delivery PRIVATE "${ORCHARD_HOST_ROOT}/src")
  # WalletManager references ChainDB/BlockStorage even in the account-only
  # executable. Keep its archive before the chainstate provider for GNU ld.
  # Task 6.3: the wallet delivery library is node-free — no chainstate_write
  # (its objects need zero symbols from it; nm audit 2026-11-07).
  target_link_libraries(dinero_orchard_index_delivery PUBLIC dinero_wallet dinero_orchard_account_replay dinero_orchard_operation_archive dinero_orchard_wallet_account sqlite3 dinero_orchard_proof_jobs dinero_orchard_ownership_inventory)
  if(TARGET test_assumeutxo_replay)
    # The service's reader definition is source-local. Bind the projection
    # tests to the actual optional implementation rather than inheriting it.
    add_test(NAME OrchardParentReplay COMMAND test_assumeutxo_replay --gtest_filter=OrchardParentReplay.*)
    set_tests_properties(OrchardParentReplay PROPERTIES TIMEOUT 180 LABELS "daemon;orchard;mandatory")
    add_test(NAME OrchardParentActivation COMMAND test_assumeutxo_replay --gtest_filter=OrchardParentActivation.*)
    set_tests_properties(OrchardParentActivation PROPERTIES TIMEOUT 180 LABELS "daemon;orchard;mandatory")
    add_test(NAME OrchardParentRetry COMMAND test_assumeutxo_replay --gtest_filter=OrchardParentRetry.*)
    set_tests_properties(OrchardParentRetry PROPERTIES TIMEOUT 180 LABELS "daemon;orchard;mandatory")
    add_test(NAME OrchardParentPlan COMMAND test_assumeutxo_replay --gtest_filter=OrchardParentPlan.*)
    set_tests_properties(OrchardParentPlan PROPERTIES TIMEOUT 180 LABELS "daemon;orchard;mandatory")
    add_test(NAME OrchardForkIntake COMMAND test_assumeutxo_replay --gtest_filter=OrchardForkIntake.*)
    set_tests_properties(OrchardForkIntake PROPERTIES TIMEOUT 180 LABELS "daemon;orchard;mandatory")
    add_test(NAME OrchardRefusal COMMAND test_assumeutxo_replay --gtest_filter=OrchardRefusal.*:OrchardRefusedBlocks.*)
    set_tests_properties(OrchardRefusal PROPERTIES TIMEOUT 180 LABELS "daemon;orchard;mandatory")
    add_test(NAME OrchardTypedFork COMMAND test_assumeutxo_replay --gtest_filter=OrchardTypedFork.*)
    set_tests_properties(OrchardTypedFork PROPERTIES TIMEOUT 180 LABELS "daemon;orchard;mandatory")
    add_test(NAME OrchardBranchReplay COMMAND test_assumeutxo_replay --gtest_filter=OrchardBranchReplay.*)
    set_tests_properties(OrchardBranchReplay PROPERTIES TIMEOUT 180 LABELS "daemon;orchard;mandatory")
    add_test(NAME OrchardForkBaseline COMMAND test_assumeutxo_replay --gtest_filter=OrchardForkBaseline.*)
    set_tests_properties(OrchardForkBaseline PROPERTIES TIMEOUT 180 LABELS "daemon;orchard;mandatory")
    add_test(NAME OrchardExtension COMMAND test_assumeutxo_replay --gtest_filter=OrchardExtension.*)
    set_tests_properties(OrchardExtension PROPERTIES TIMEOUT 180 LABELS "daemon;orchard;mandatory")
    add_test(NAME OrchardHistoryCapture COMMAND test_assumeutxo_replay --gtest_filter=OrchardHistoryCapture.*)
    set_tests_properties(OrchardHistoryCapture PROPERTIES TIMEOUT 180 LABELS "daemon;orchard;mandatory")
    add_test(NAME OrchardBranchAncestry COMMAND test_assumeutxo_replay --gtest_filter=OrchardBranchAncestry.*)
    set_tests_properties(OrchardBranchAncestry PROPERTIES TIMEOUT 180 LABELS "daemon;orchard;mandatory")
    add_test(NAME OrchardDownloadPeerCredit COMMAND test_assumeutxo_replay --gtest_filter=OrchardDownloadPeerCredit.*)
    set_tests_properties(OrchardDownloadPeerCredit PROPERTIES TIMEOUT 180 LABELS "daemon;orchard;mandatory")
    add_test(NAME OrchardProofHandoff COMMAND test_assumeutxo_replay --gtest_filter=OrchardProofHandoff.*)
    set_tests_properties(OrchardProofHandoff PROPERTIES TIMEOUT 180 LABELS "daemon;orchard;mandatory")
    # Keep the new inverse regressions independent of the existing catalog suite.
    add_test(NAME OrchardCompactInverse COMMAND test_assumeutxo_replay --gtest_filter=OrchardCompactInverse.*)
    set_tests_properties(OrchardCompactInverse PROPERTIES TIMEOUT 120 LABELS "daemon;orchard;storage;mandatory")
    add_test(NAME OrchardCompactHandoff COMMAND test_assumeutxo_replay --gtest_filter=OrchardCompactHandoff.*)
    set_tests_properties(OrchardCompactHandoff PROPERTIES TIMEOUT 120 LABELS "daemon;orchard;storage;mandatory")
    add_test(NAME OrchardCompactIndex COMMAND test_assumeutxo_replay --gtest_filter=OrchardCompactIndex.*)
    set_tests_properties(OrchardCompactIndex PROPERTIES TIMEOUT 120 LABELS "daemon;orchard;storage;mandatory")
    add_test(NAME OrchardCompactUndoHandoff COMMAND test_assumeutxo_replay --gtest_filter=OrchardCompactUndoHandoff.*)
    set_tests_properties(OrchardCompactUndoHandoff PROPERTIES TIMEOUT 120 LABELS "daemon;orchard;storage;mandatory")
    add_test(NAME OrchardCompactHistoricalUndo COMMAND test_assumeutxo_replay --gtest_filter=OrchardCompactHistoricalUndo.*)
    set_tests_properties(OrchardCompactHistoricalUndo PROPERTIES TIMEOUT 120 LABELS "daemon;orchard;storage;mandatory")
    add_test(NAME OrchardCompactGlobalIndex COMMAND test_assumeutxo_replay --gtest_filter=OrchardCompactGlobalIndex.*)
    set_tests_properties(OrchardCompactGlobalIndex PROPERTIES TIMEOUT 120 LABELS "daemon;orchard;storage;mandatory")
    # Each case constructs and verifies genuine Orchard proofs and durable
    # stores. A growing suite must not share one case's 180-second budget.
    # Register the source cases automatically so new regressions cannot be
    # omitted from CTest; keep the original assertions, labels and deadline.
    include(GoogleTest)
    function(dinero_add_compact_cases header labels)
      gtest_add_tests(TARGET test_assumeutxo_replay
        SOURCES "${ORCHARD_HOST_ROOT}/tests/daemon/${header}"
        TEST_LIST cases)
      if(NOT cases)
        message(FATAL_ERROR "No compact regression cases found in ${header}")
      endif()
      set_tests_properties(${cases} PROPERTIES TIMEOUT 180
        ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "${labels}")
    endfunction()
    dinero_add_compact_cases("orchard_compact_header_binding_checks.h" "daemon;orchard;storage;mandatory")
    add_test(NAME OrchardCompactHeaderRetention COMMAND test_assumeutxo_replay --gtest_filter=OrchardCompactHeaderRetention.*)
    set_tests_properties(OrchardCompactHeaderRetention PROPERTIES TIMEOUT 180 LABELS "daemon;orchard;storage;mandatory")
    add_test(NAME OrchardCompactHeaderTransition COMMAND test_assumeutxo_replay --gtest_filter=OrchardCompactHeaderTransition.*)
    set_tests_properties(OrchardCompactHeaderTransition PROPERTIES TIMEOUT 180 LABELS "daemon;orchard;storage;mandatory")
    dinero_add_compact_cases("orchard_compact_boundary_audit_checks.h" "daemon;orchard;storage;mandatory")
    # The boundary-audit and transition headers register each historical case
    # separately. Suite-wide registrations would run those cases twice.
    dinero_add_compact_cases("orchard_outgoing_handoff_checks.h" "daemon;orchard;storage;mandatory")
    dinero_add_compact_cases("orchard_compact_transition_checks.h" "daemon;orchard;storage;mandatory")
    # These continuous two-edge recovery cases pass in 102-106 seconds on
    # Linux alone, but compete for the prover and durable-store I/O when
    # scheduled together. Preserve their full history and 180-second limits.
    set_tests_properties(
      OrchardOutgoingHandoff.HistoricalRangeWriterTwoEdgesRoundTripAndAbandonment
      OrchardCompactTransition.HistoricalCommittedPrefixReopensAndRetriesRemainingEdge
      PROPERTIES RUN_SERIAL TRUE)
    dinero_add_compact_cases("orchard_compact_network_checks.h" "daemon;orchard;p2p;storage;mandatory")
    dinero_add_compact_cases("orchard_compact_queued_ingress_checks.h" "daemon;orchard;storage;mandatory")
    add_test(NAME OrchardCompactHeaderRestore COMMAND test_assumeutxo_replay --gtest_filter=OrchardCompactHeaderRestore.*)
    set_tests_properties(OrchardCompactHeaderRestore PROPERTIES TIMEOUT 180 LABELS "daemon;orchard;headers;storage;mandatory")
    dinero_add_compact_cases("orchard_compact_start_checks.h" "daemon;orchard;storage;mandatory")
    dinero_add_compact_cases("orchard_compact_startup_audit_checks.h" "daemon;orchard;storage;mandatory")
    target_compile_definitions(test_assumeutxo_replay PRIVATE DINERO_TEST_ORCHARD_ORIGIN=1)
    target_link_libraries(test_assumeutxo_replay PRIVATE dinero_orchard_index_delivery)
  endif()
  if(TARGET dinero_core)
    target_link_libraries(dinero_core PUBLIC dinero_orchard_index_delivery)
    # Task 6.3: the R1 recovery adapter is node code; dinero_core links it.
    add_library(dinero_orchard_recovery_adapter STATIC
      "${ORCHARD_HOST_ROOT}/src/wallet/runtime_wallet_recovery_service.cpp")
    target_include_directories(dinero_orchard_recovery_adapter PRIVATE
      "${ORCHARD_HOST_ROOT}/src" "${ORCHARD_HOST_ROOT}/src/daemon")
    target_include_directories(dinero_orchard_recovery_adapter BEFORE PRIVATE
      "${ORCHARD_HOST_ROOT}/third_party/rocksdb/include")
    target_link_libraries(dinero_orchard_recovery_adapter PUBLIC dinero_orchard_index_delivery)
    target_link_libraries(dinero_core PUBLIC dinero_orchard_recovery_adapter)
  endif()

  if(TARGET dinero_core)
    target_link_libraries(dinero_core PUBLIC dinero_orchard_chainstate_write)
  endif()
  add_library(dinero_orchard_archive_reader STATIC "${ORCHARD_HOST_ROOT}/src/wallet/orchard_archive_reader.cpp")
  target_link_libraries(dinero_orchard_archive_reader PUBLIC dinero_orchard_account_metadata)
  add_library(dinero_orchard_ownership_inventory STATIC "${ORCHARD_HOST_ROOT}/src/wallet/orchard_ownership_inventory.cpp")
  target_link_libraries(dinero_orchard_ownership_inventory PUBLIC dinero_wallet_catalog dinero_orchard_archive_reader)
  add_library(dinero_orchard_operation_archive STATIC "${ORCHARD_HOST_ROOT}/src/wallet/orchard_operation_archive.cpp")
  target_link_libraries(dinero_orchard_operation_archive PUBLIC dinero_orchard_wallet_account dinero_orchard_archive_reader)
  add_library(dinero_orchard_chain_restore STATIC "${ORCHARD_HOST_ROOT}/src/wallet/orchard_chain_restore.cpp")
  target_link_libraries(dinero_orchard_chain_restore PUBLIC dinero_orchard_wallet_account dinero_orchard_block_staging)
endif()
if(DINERO_ORCHARD_BUILD_TESTS)
  # Fail closed if the host monetary constant changes or cannot be read.
  # The C++ test compares this host value to both its own value and Rust's ABI.
  file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../../include/consensus/tx_validation.h"
    ORCHARD_HOST_MONEY_LINE REGEX "^constexpr uint64_t MAX_MONEY = [0-9]+ULL;")
  list(LENGTH ORCHARD_HOST_MONEY_LINE ORCHARD_HOST_MONEY_COUNT)
  if(NOT ORCHARD_HOST_MONEY_COUNT EQUAL 1)
    message(FATAL_ERROR "Cannot determine unique host MAX_MONEY for Orchard gate")
  endif()
  string(REGEX MATCH "[0-9]+ULL" ORCHARD_HOST_MAX_MONEY "${ORCHARD_HOST_MONEY_LINE}")
  add_executable(test_orchard_backend tests/backend.cpp)
  target_include_directories(test_orchard_backend PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../include")
  target_compile_definitions(test_orchard_backend PRIVATE DINERO_HOST_MAX_MONEY=${ORCHARD_HOST_MAX_MONEY})
  target_link_libraries(test_orchard_backend PRIVATE dinero_orchard_backend)
  add_test(NAME OrchardBackendCpp COMMAND test_orchard_backend "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  add_executable(test_orchard_wallet tests/wallet.cpp)
  target_link_libraries(test_orchard_wallet PRIVATE dinero_orchard_backend)
  add_test(NAME OrchardWalletKeys COMMAND test_orchard_wallet)
  add_executable(test_orchard_wallet_shield tests/wallet_shield.cpp)
  target_link_libraries(test_orchard_wallet_shield PRIVATE dinero_orchard_backend)
  add_test(NAME OrchardWalletShield COMMAND test_orchard_wallet_shield)
  add_executable(test_orchard_wallet_spend tests/wallet_spend.cpp)
  target_link_libraries(test_orchard_wallet_spend PRIVATE dinero_orchard_backend)
  add_test(NAME OrchardWalletSpend COMMAND test_orchard_wallet_spend)
  add_executable(test_orchard_wallet_storage tests/wallet_storage.cpp)
  target_link_libraries(test_orchard_wallet_storage PRIVATE dinero_orchard_wallet_storage)
  add_test(NAME OrchardWalletStorage COMMAND test_orchard_wallet_storage)
  add_executable(test_orchard_transaction_reader "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_transaction_reader.cpp")
  target_link_libraries(test_orchard_transaction_reader PRIVATE dinero_transaction_reader)
  if(TARGET dinero_consensus_core)
    target_compile_definitions(test_orchard_transaction_reader PRIVATE DINERO_READER_ROOT_BLOCK_TESTS=1)
    # The pure core archive intentionally omits runtime chain selection; its
    # real block/Utreexo codec needs the canonical implementation in this test.
    target_sources(test_orchard_transaction_reader PRIVATE "${ORCHARD_HOST_ROOT}/src/consensus/chainparams_impl.cpp")
  endif()
  add_test(NAME OrchardTransactionReader COMMAND test_orchard_transaction_reader "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  add_executable(test_orchard_coin_snapshot "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_coin_snapshot.cpp")
  target_link_libraries(test_orchard_coin_snapshot PRIVATE dinero_transaction_reader)
  add_test(NAME OrchardCoinSnapshot COMMAND test_orchard_coin_snapshot "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  add_executable(test_orchard_transparent "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_transparent.cpp")
  target_link_libraries(test_orchard_transparent PRIVATE dinero_orchard_transparent)
  add_test(NAME OrchardTransparent COMMAND test_orchard_transparent "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  add_executable(test_orchard_authorization "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_authorization.cpp")
  target_link_libraries(test_orchard_authorization PRIVATE dinero_orchard_transparent)
  add_test(NAME OrchardAuthorization COMMAND test_orchard_authorization "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  add_executable(test_orchard_state_transition "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_state_transition.cpp")
  target_link_libraries(test_orchard_state_transition PRIVATE dinero_orchard_transparent)
  add_test(NAME OrchardStateTransition COMMAND test_orchard_state_transition "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  if(DINERO_SHIELDED_REGTEST_FORK)
    add_executable(test_dinero_funding "${ORCHARD_HOST_ROOT}/tests/consensus/test_dinero_funding.cpp")
    target_link_libraries(test_dinero_funding PRIVATE dinero_orchard_transparent)
    add_test(NAME DineroFunding COMMAND test_dinero_funding "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures" "${FORK_ROOT}/tests/vectors")
    set_tests_properties(DineroFunding PROPERTIES TIMEOUT 120 LABELS "orchard")
  endif()
  add_executable(test_orchard_transaction_context "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_transaction_context.cpp")
  target_link_libraries(test_orchard_transaction_context PRIVATE dinero_orchard_transparent)
  add_test(NAME OrchardTransactionContext COMMAND test_orchard_transaction_context "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  set_tests_properties(OrchardTransactionContext PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE
    ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;integration-staging")
  # Windows builds the standalone cycle fixture on demand for installer tests.
  # The coupled daemon and copied-datadir tool are only available on POSIX.
  if(NOT WIN32 AND TARGET test_orchard_wallet_cycle_daemon)
    if(NOT TARGET migrate_shielded_datadir)
      message(FATAL_ERROR "OrchardDaemonWalletCycle requires the native copied-datadir migration target")
    endif()
    add_dependencies(test_orchard_wallet_cycle_daemon migrate_shielded_datadir)
    add_test(NAME OrchardCatalogReadRetry COMMAND python3 -B
      ${ORCHARD_HOST_ROOT}/tests/integration/test_orchard_catalog_read_retry.py)
    set_tests_properties(OrchardCatalogReadRetry PROPERTIES
      LABELS "integration;orchard;wallet;regression" TIMEOUT 30)
    add_test(NAME OrchardDaemonWalletCycle COMMAND python3
      ${ORCHARD_HOST_ROOT}/tests/integration/test_orchard_daemon_wallet_cycle.py
      $<TARGET_FILE:test_orchard_wallet_cycle_daemon>
      $<TARGET_FILE:migrate_shielded_datadir>)
    # This full wallet lifecycle performs repeated daemon restarts and reindexes;
    # a normal-priority Linux run took 1159s, beyond the former 900s limit.
    set_tests_properties(OrchardDaemonWalletCycle PROPERTIES
      LABELS "integration;e2e-daemon;orchard;wallet;restart;reorg;mandatory"
      TIMEOUT 1800 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2")
    if(NOT TARGET test_orchard_coupled_cycle_daemon)
      message(FATAL_ERROR "OrchardCoupledWalletCycle requires its coupled release daemon")
    endif()
    add_dependencies(test_orchard_coupled_cycle_daemon migrate_shielded_datadir)
    add_test(NAME OrchardCoupledWalletCycle COMMAND python3 -B
      ${ORCHARD_HOST_ROOT}/tests/integration/test_orchard_daemon_wallet_cycle.py
      $<TARGET_FILE:test_orchard_coupled_cycle_daemon>
      $<TARGET_FILE:migrate_shielded_datadir> --coupled-release)
    set_tests_properties(OrchardCoupledWalletCycle PROPERTIES
      LABELS "integration;e2e-daemon;orchard;wallet;restart;reorg;consensus;mandatory"
      TIMEOUT 900 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2")
  endif()

  if(TARGET test_daemon_service_release)
    add_test(NAME RuntimeDaemonProvider COMMAND python3
      ${ORCHARD_HOST_ROOT}/tests/integration/test_runtime_daemon_provider.py
      $<TARGET_FILE:test_daemon_service_release>)
    set_tests_properties(RuntimeDaemonProvider PROPERTIES
      LABELS "integration;e2e-daemon;orchard;mandatory" TIMEOUT 180 RUN_SERIAL TRUE)
  endif()

  if(TARGET dinero_orchard_block_staging)
    add_executable(test_orchard_runtime_reader
      "${ORCHARD_HOST_ROOT}/tests/daemon/test_orchard_runtime_reader.cpp"
      "${ORCHARD_HOST_ROOT}/src/daemon/config.cpp"
      "${ORCHARD_HOST_ROOT}/tests/stubs/mempool_test_stubs.cpp"
      "${ORCHARD_HOST_ROOT}/tests/stubs/daemon_test_stubs.cpp")
    target_include_directories(test_orchard_runtime_reader PRIVATE "${ORCHARD_HOST_ROOT}/src")
    target_link_libraries(test_orchard_runtime_reader PRIVATE dinero_core dinero_orchard_runtime_reader dinero_orchard_block_staging)
    add_test(NAME OrchardRuntimeReader COMMAND test_orchard_runtime_reader "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardRuntimeReader PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE LABELS "orchard;storage;integration-staging")
    # Reuse the honest, fully staged storage fixture; only the test executable
    # includes service assertions. No test define is applied to a library.
    add_executable(test_orchard_service_startup
      "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_block_staging.cpp"
      "${ORCHARD_HOST_ROOT}/src/daemon/config.cpp"
      "${ORCHARD_HOST_ROOT}/tests/stubs/mempool_test_stubs.cpp"
      "${ORCHARD_HOST_ROOT}/tests/stubs/daemon_test_stubs.cpp")
    target_compile_definitions(test_orchard_service_startup PRIVATE DINERO_TEST_ORCHARD_SERVICE_STARTUP=1)
    target_include_directories(test_orchard_service_startup PRIVATE "${ORCHARD_HOST_ROOT}/src")
    target_link_libraries(test_orchard_service_startup PRIVATE dinero_core dinero_orchard_chainstate_write dinero_orchard_block_staging)
    add_test(NAME OrchardServiceDeliverySource COMMAND test_orchard_service_startup --service-delivery-source "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardServiceDeliverySource PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;daemon;storage;integration-staging")
    add_test(NAME OrchardServiceStartup COMMAND test_orchard_service_startup --service-startup "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardServiceStartup PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;daemon;storage;integration-staging")
    add_test(NAME OrchardServiceReorgPlan COMMAND test_orchard_service_startup --service-reorg-plan "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardServiceReorgPlan PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;daemon;storage;integration-staging")
    add_test(NAME OrchardServiceForkPoint COMMAND test_orchard_service_startup --service-fork-point "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardServiceForkPoint PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;daemon;storage;integration-staging")
    add_test(NAME OrchardServiceConnect COMMAND test_orchard_service_startup --service-connect "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardServiceConnect PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;daemon;storage;integration-staging")
    add_test(NAME OrchardServiceDisconnect COMMAND test_orchard_service_startup --service-disconnect "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardServiceDisconnect PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;daemon;storage;integration-staging")
    add_test(NAME OrchardServiceUndoCoverage COMMAND test_orchard_service_startup --service-undo-coverage "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardServiceUndoCoverage PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;daemon;storage;integration-staging")
    add_executable(test_orchard_operation_archive "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_operation_archive.cpp")
    target_link_libraries(test_orchard_operation_archive PRIVATE dinero_orchard_operation_archive)
    add_test(NAME OrchardOperationArchive COMMAND test_orchard_operation_archive "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardOperationArchive PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;wallet;storage;integration-staging")
    add_executable(test_orchard_chain_restore "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_chain_restore.cpp" "${ORCHARD_HOST_ROOT}/src/common/logger.cpp")
    target_link_libraries(test_orchard_chain_restore PRIVATE dinero_orchard_chain_restore)
    target_include_directories(test_orchard_chain_restore PRIVATE "${ORCHARD_HOST_ROOT}/src")
    add_test(NAME OrchardChainRestore COMMAND test_orchard_chain_restore "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardChainRestore PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;wallet;storage;integration-staging")
    add_executable(test_orchard_wallet_account "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_wallet_account.cpp")
    target_link_libraries(test_orchard_wallet_account PRIVATE dinero_orchard_wallet_account)
    add_test(NAME OrchardWalletAccount COMMAND test_orchard_wallet_account "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardWalletAccount PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;wallet;integration-staging")
    add_executable(test_orchard_proof_jobs "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_proof_jobs.cpp")
    target_link_libraries(test_orchard_proof_jobs PRIVATE dinero_orchard_proof_jobs)
    add_test(NAME OrchardProofJobs COMMAND test_orchard_proof_jobs "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardProofJobs PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;wallet;integration-staging")
    add_executable(test_orchard_operation_queue "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_operation_queue.cpp")
    target_link_libraries(test_orchard_operation_queue PRIVATE dinero_orchard_operation_queue)
    add_test(NAME OrchardWalletOperations COMMAND test_orchard_operation_queue "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardWalletOperations PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;wallet;integration-staging")
    add_executable(test_orchard_wallet_scan "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_wallet_scan.cpp")
    target_link_libraries(test_orchard_wallet_scan PRIVATE dinero_orchard_wallet_scan)
    add_test(NAME OrchardWalletScan COMMAND test_orchard_wallet_scan "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardWalletScan PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;wallet;integration-staging")
    add_executable(test_orchard_candidate_coin_view
      "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_candidate_coin_view.cpp")
    target_link_libraries(test_orchard_candidate_coin_view PRIVATE dinero_orchard_block_coins)
    add_test(NAME OrchardCandidateCoinView COMMAND test_orchard_candidate_coin_view "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardCandidateCoinView PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE
      ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;integration-staging")
    add_executable(test_orchard_forest_transition
      "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_forest_transition.cpp")
    target_link_libraries(test_orchard_forest_transition PRIVATE dinero_orchard_block_coins)
    add_test(NAME OrchardForestTransition COMMAND test_orchard_forest_transition "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardForestTransition PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE
      ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;integration-staging")
    add_executable(test_orchard_header
      "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_header.cpp"
      "${ORCHARD_HOST_ROOT}/src/consensus/header_chain.cpp"
      "${ORCHARD_HOST_ROOT}/src/consensus/header_store.cpp"
      "${ORCHARD_HOST_ROOT}/src/consensus/genesis_canonical.cpp"
      "${ORCHARD_HOST_ROOT}/src/common/logger.cpp")
        # Task 6.1a: declares RocksDB itself (consensus no longer exports it).
    target_include_directories(test_orchard_header BEFORE PRIVATE "${ORCHARD_HOST_ROOT}/third_party/rocksdb/include")
target_link_libraries(test_orchard_header PRIVATE dinero_orchard_header)
    # After the main block: GNU ld needs RocksDB to follow consensus (I1).
    target_link_libraries(test_orchard_header PRIVATE RocksDB::rocksdb)
    target_include_directories(test_orchard_header PRIVATE "${ORCHARD_HOST_ROOT}/src")
    add_test(NAME OrchardHeader COMMAND test_orchard_header)
    set_tests_properties(OrchardHeader PROPERTIES TIMEOUT 120 LABELS "orchard;integration-staging")
    add_executable(test_orchard_block_filter "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_block_filter.cpp")
    target_link_libraries(test_orchard_block_filter PRIVATE dinero_orchard_block_coins)
    add_test(NAME OrchardBlockFilter COMMAND test_orchard_block_filter "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardBlockFilter PROPERTIES LABELS "orchard;consensus;integration-staging" TIMEOUT 600 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2")
    add_executable(test_orchard_resources
      "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_resources.cpp")
    target_link_libraries(test_orchard_resources PRIVATE dinero_orchard_block_coins)
    add_test(NAME OrchardResources COMMAND test_orchard_resources "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardResources PROPERTIES LABELS "orchard;consensus;integration-staging" TIMEOUT 600 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2")
    add_executable(test_orchard_block_coins
      "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_block_coins.cpp")
    target_link_libraries(test_orchard_block_coins PRIVATE dinero_orchard_block_coins)
    add_test(NAME OrchardBlockCoins COMMAND test_orchard_block_coins "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardBlockCoins PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE
      ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;integration-staging")
    add_executable(test_orchard_block_reader
      "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_block_reader.cpp"
      "${ORCHARD_HOST_ROOT}/src/consensus/chainparams_impl.cpp")
    target_link_libraries(test_orchard_block_reader PRIVATE dinero_orchard_block_reader)
    add_test(NAME OrchardBlockReader COMMAND test_orchard_block_reader "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardBlockReader PROPERTIES TIMEOUT 120 LABELS "orchard;serialization;integration-staging")
    add_executable(test_utxo_publication
      "${ORCHARD_HOST_ROOT}/tests/consensus/test_utxo_publication.cpp"
      "${ORCHARD_HOST_ROOT}/src/common/logger.cpp")
    target_link_libraries(test_utxo_publication PRIVATE dinero_orchard_block_staging dinero_crypto RocksDB::rocksdb)
    add_test(NAME OrchardMemoryPublication COMMAND test_utxo_publication)
    set_tests_properties(OrchardMemoryPublication PROPERTIES TIMEOUT 60 LABELS "orchard;consensus;integration-staging")
    add_executable(test_orchard_legacy_accounting
      "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_legacy_accounting.cpp"
      "${ORCHARD_HOST_ROOT}/src/common/logger.cpp")
    target_link_libraries(test_orchard_legacy_accounting PRIVATE dinero_orchard_block_staging RocksDB::rocksdb)
    add_test(NAME OrchardLegacyAccounting COMMAND test_orchard_legacy_accounting)
    set_tests_properties(OrchardLegacyAccounting PROPERTIES TIMEOUT 120 LABELS "orchard;consensus;storage;integration-staging")
    add_executable(test_orchard_state_root
      "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_state_root.cpp"
      "${ORCHARD_HOST_ROOT}/src/common/logger.cpp")
    target_link_libraries(test_orchard_state_root PRIVATE dinero_orchard_state_root dinero_orchard_block_staging RocksDB::rocksdb)
    add_test(NAME OrchardStateRoot COMMAND test_orchard_state_root "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    add_executable(test_orchard_snapshot
      "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_snapshot.cpp"
      "${ORCHARD_HOST_ROOT}/src/common/logger.cpp")
    target_link_libraries(test_orchard_snapshot PRIVATE GTest::gtest_main dinero_orchard_snapshot)
    add_test(NAME OrchardSnapshotSection COMMAND test_orchard_snapshot)
    set_tests_properties(OrchardSnapshotSection PROPERTIES LABELS "orchard;snapshot;mandatory" TIMEOUT 60)
    set_tests_properties(OrchardStateRoot PROPERTIES TIMEOUT 120 LABELS "orchard;consensus;storage;integration-staging")
    add_executable(test_orchard_state_commitment
      "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_state_commitment.cpp"
      "${ORCHARD_HOST_ROOT}/src/consensus/state_commitment.cpp")
    target_link_libraries(test_orchard_state_commitment PRIVATE dinero_core)
    add_test(NAME OrchardStateCommitment COMMAND test_orchard_state_commitment)
    set_tests_properties(OrchardStateCommitment PROPERTIES TIMEOUT 60 LABELS "orchard;consensus;encoding;integration-staging")
    add_executable(test_orchard_account_delivery
      "${ORCHARD_HOST_ROOT}/src/daemon/lightning_stubs.cpp"
      "${ORCHARD_HOST_ROOT}/tests/stubs/mempool_test_stubs.cpp"
      "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_wallet_account.cpp"
      "${ORCHARD_HOST_ROOT}/src/sqlite_open.cpp"
      "${ORCHARD_HOST_ROOT}/src/common/logger.cpp")
    target_compile_definitions(test_orchard_account_delivery PRIVATE DINERO_TEST_BOUND_ACCOUNT=1)
    target_include_directories(test_orchard_account_delivery PRIVATE "${ORCHARD_HOST_ROOT}/src")
    target_link_libraries(test_orchard_account_delivery PRIVATE dinero_orchard_index_delivery)
    add_test(NAME OrchardAccountDelivery COMMAND test_orchard_account_delivery "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardAccountDelivery PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;wallet;storage;integration-staging")
    add_executable(test_orchard_index_delivery
      "${ORCHARD_HOST_ROOT}/src/daemon/lightning_stubs.cpp"
      "${ORCHARD_HOST_ROOT}/tests/stubs/mempool_test_stubs.cpp"
      "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_block_staging.cpp"
      "${ORCHARD_HOST_ROOT}/src/sqlite_open.cpp"
      "${ORCHARD_HOST_ROOT}/src/common/logger.cpp")
    target_compile_definitions(test_orchard_index_delivery PRIVATE DINERO_TEST_ORCHARD_INDEX_DELIVERY=1)
    target_include_directories(test_orchard_index_delivery PRIVATE "${ORCHARD_HOST_ROOT}/src")
    target_link_libraries(test_orchard_index_delivery PRIVATE dinero_orchard_index_delivery)
    add_test(NAME OrchardIndexDelivery COMMAND test_orchard_index_delivery --index-delivery "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardIndexDelivery PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;wallet;storage;integration-staging")
    add_executable(test_runtime_prefix_storage
      "${ORCHARD_HOST_ROOT}/tests/daemon/test_runtime_prefix_storage.cpp"
      "${ORCHARD_HOST_ROOT}/src/common/logger.cpp")
    target_link_libraries(test_runtime_prefix_storage PRIVATE dinero_orchard_account_replay dinero_orchard_chainstate_write dinero_orchard_block_staging dinero_crypto RocksDB::rocksdb)
    target_include_directories(test_runtime_prefix_storage PRIVATE "${ORCHARD_HOST_ROOT}/src")
    add_test(NAME RuntimePrefixStorage COMMAND test_runtime_prefix_storage "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(RuntimePrefixStorage PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE
      ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;wallet;storage;component")
    add_executable(test_runtime_replay_branch_views
      "${ORCHARD_HOST_ROOT}/tests/wallet/test_runtime_replay_branch_views.cpp"
      "${ORCHARD_HOST_ROOT}/src/common/logger.cpp")
    # The fixture's core closure discovers chainstate-write references after
    # GNU ld's first archive pass. Pull its one object in on that first pass.
    target_link_libraries(test_runtime_replay_branch_views PRIVATE
      dinero_orchard_account_replay
      "$<$<PLATFORM_ID:Linux>:-Wl,--whole-archive>"
      dinero_orchard_chainstate_write
      "$<$<PLATFORM_ID:Linux>:-Wl,--no-whole-archive>"
      dinero_orchard_block_staging dinero_crypto RocksDB::rocksdb)
    target_include_directories(test_runtime_replay_branch_views PRIVATE "${ORCHARD_HOST_ROOT}/src")
    add_test(NAME RuntimeReplayBranchViews COMMAND test_runtime_replay_branch_views "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(RuntimeReplayBranchViews PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE
      ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;wallet;replay;component")
    add_executable(test_orchard_block_staging
      "${ORCHARD_HOST_ROOT}/tests/consensus/test_orchard_block_staging.cpp"
      "${ORCHARD_HOST_ROOT}/src/common/logger.cpp")
    target_link_libraries(test_orchard_block_staging PRIVATE dinero_orchard_account_replay dinero_orchard_chainstate_write dinero_orchard_block_staging dinero_crypto RocksDB::rocksdb)
    # Match the neighboring service-startup executable's runtime closure.
    # The central fixture hook attaches real Mempool transitions and retains
    # only the existing unrelated Vault observer isolation.
    target_sources(test_orchard_block_staging PRIVATE
      "${ORCHARD_HOST_ROOT}/src/daemon/config.cpp")
    target_link_libraries(test_orchard_block_staging PRIVATE dinero_core)
    target_include_directories(test_orchard_block_staging PRIVATE "${ORCHARD_HOST_ROOT}/src")
    add_test(NAME OrchardBlockStaging COMMAND test_orchard_block_staging "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    add_test(NAME OrchardAtomicCrash COMMAND test_orchard_block_staging --crash-lifecycle "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    add_test(NAME OrchardCommitOwner COMMAND test_orchard_block_staging --commit-owner "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    add_test(NAME OrchardRuntimeOutbox COMMAND test_orchard_block_staging --runtime-outbox "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    add_test(NAME OrchardIndexedCommit COMMAND test_orchard_block_staging --indexed-commit "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    set_tests_properties(OrchardBlockStaging OrchardAtomicCrash OrchardCommitOwner OrchardIndexedCommit OrchardRuntimeOutbox PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE
      ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;storage;integration-staging")
  endif()
  add_test(NAME OrchardBackendRust COMMAND ${ORCHARD_CARGO} +${ORCHARD_RUST_TOOLCHAIN} test --locked --release --jobs 2 ${ORCHARD_CARGO_TEST_TARGET}
    --manifest-path "${CMAKE_CURRENT_SOURCE_DIR}/Cargo.toml" --target-dir "${ORCHARD_TARGET_DIR}"
    -- --test-threads=1)
  set_tests_properties(OrchardBackendCpp OrchardBackendRust OrchardWalletKeys OrchardWalletShield OrchardWalletSpend OrchardWalletStorage OrchardTransactionReader OrchardCoinSnapshot OrchardTransparent OrchardAuthorization OrchardStateTransition PROPERTIES
    TIMEOUT 600 RUN_SERIAL TRUE ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard;integration-staging")
  if(DINERO_SHIELDED_POOL)
    # The library that this build ships, from the same prepared sources.
    add_test(NAME DineroPoolRust COMMAND ${CMAKE_COMMAND} -E env ${FORK_CARGO_ENV}
      ${ORCHARD_CARGO} +${ORCHARD_RUST_TOOLCHAIN} test --frozen --release --lib --jobs 2 ${ORCHARD_CARGO_TEST_TARGET}
      --manifest-path "${ORCHARD_MANIFEST}" --target-dir "${ORCHARD_TARGET_DIR}")
    set_tests_properties(DineroPoolRust PROPERTIES TIMEOUT 1200 RUN_SERIAL TRUE
      ENVIRONMENT "RAYON_NUM_THREADS=2" LABELS "orchard")
  endif()
  if(WIN32)
    set_property(TEST OrchardBackendRust APPEND PROPERTY ENVIRONMENT
      "CARGO_TARGET_X86_64_PC_WINDOWS_MSVC_RUSTFLAGS=-C target-feature=-crt-static")
    if(DINERO_SHIELDED_POOL)
      set_property(TEST DineroPoolRust APPEND PROPERTY ENVIRONMENT
        "CARGO_TARGET_X86_64_PC_WINDOWS_MSVC_RUSTFLAGS=-C target-feature=-crt-static")
    endif()
  endif()

endif()

# Task 6.3 R4: standalone wallet recovery through the fake R1 source. With
# the SelectedOrchardBlockContext extraction (owner decision 2026-11-07),
# this target's whole link closure is node-free — verified by
# check_link_closure --gate W6: 0 violations (task-6.3b-r4closure_on.log).
if(TARGET dinero_orchard_index_delivery)
  add_executable(test_wallet_recovery_without_node
    "${ORCHARD_HOST_ROOT}/tests/wallet/test_wallet_recovery_without_node.cpp")
  target_include_directories(test_wallet_recovery_without_node PRIVATE
    "${ORCHARD_HOST_ROOT}/include" "${ORCHARD_HOST_ROOT}")
  target_link_libraries(test_wallet_recovery_without_node PRIVATE
    dinero_orchard_index_delivery
    dinero_orchard_account_replay
    dinero_wallet
    sqlite3)
  add_test(NAME WalletRecoveryWithoutNode COMMAND test_wallet_recovery_without_node)
  set_tests_properties(WalletRecoveryWithoutNode PROPERTIES TIMEOUT 120
    LABELS "orchard;wallet;separation")
endif()
