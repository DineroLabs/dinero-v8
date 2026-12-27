cmake_minimum_required(VERSION 3.20)
# Project name is lowercase `dinero` to match the target monorepo
# repository name (DineroLabs/dinero). The daemon,
# CLI, Qt GUI, and solo miner all derive their version from this
# declaration; in-tree subprojects consume DINERO_MONOREPO_VERSION below.
project(dinero VERSION 8.2.11 LANGUAGES C CXX)
# Every shipping Rust dependency is staged from the pinned Dinero-owned
# archive before CMake can invoke Cargo. A missing or changed source fails the
# configure step; Cargo's repository config also forbids network fallback.
if(NOT "$ENV{DINERO_SHIELDED_QUALIFICATION}" STREQUAL "1")
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  execute_process(
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/rust/owned_sources/materialize.py"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    RESULT_VARIABLE DINERO_OWNED_RUST_RESULT
    OUTPUT_VARIABLE DINERO_OWNED_RUST_OUTPUT
    ERROR_VARIABLE DINERO_OWNED_RUST_ERROR)
  if(NOT DINERO_OWNED_RUST_RESULT EQUAL 0)
    message(FATAL_ERROR "Dinero-owned Rust source verification failed: ${DINERO_OWNED_RUST_ERROR}")
  endif()
  message(STATUS "${DINERO_OWNED_RUST_OUTPUT}")
endif()
# In-tree subprojects consume this value instead of each independently deciding
# the version of binaries shipped in the same release bundle. Standalone builds
# retain a local fallback in their own CMakeLists.txt.
set(DINERO_MONOREPO_VERSION "${PROJECT_VERSION}")

# Every build with the Orchard backend contains the Dinero shielded pool. This is
# no option: a program without it could not follow the chain past the first block
# of the pool, which include/consensus/dinero_shielded_profile.h sets.
option(DINERO_SHIELDED_REGTEST_FORK "Test builds only: start both shielded pools early on regtest" OFF)
if(DINERO_SHIELDED_REGTEST_FORK)
  set(DINERO_BUILD_ORCHARD_BACKEND ON)
  set(DINERO_SHIELDED_POOL ON)
  add_compile_definitions(DINERO_SHIELDED_REGTEST_FORK=1)
elseif(NOT DINERO_BUILD_ORCHARD_BACKEND OR "$ENV{DINERO_SHIELDED_QUALIFICATION}" STREQUAL "1")
  # The qualification variants replace the Orchard sources that the pool needs.
  set(DINERO_SHIELDED_POOL OFF)
else()
  set(DINERO_SHIELDED_POOL ON)
endif()
if(DINERO_SHIELDED_POOL)
  add_compile_definitions(DINERO_SHIELDED_POOL=1)
endif()

option(DINERO_ENABLE_COMPACT_REGTEST "Enable regtest-only compact activation overrides and qualification tools" OFF)
if(DINERO_ENABLE_COMPACT_REGTEST)
  add_compile_definitions(DINERO_ENABLE_COMPACT_REGTEST=1)
endif()

# Enable Objective-C++ at the root scope on Apple platforms so that
# qt/ (which has .mm sources via Qt6 + macOS native frameworks like
# CoreImage / AppKit) can rely on CMAKE_OBJCXX_COMPILE_OBJECT being
# set during the generate phase. Pre-consolidation qt/ enabled this
# language itself in standalone mode; in add_subdirectory mode CMake
# needs OBJCXX known at the top-level project scope to wire
# generate-time compile rules.
if(APPLE)
  enable_language(OBJCXX)
endif()

# Export compile_commands.json for clangd and related tooling.
# Harmless for generators that do not use it, and helpful for editor parity.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ═══════════════════════════════════════════════════════════════════════════
# Prevent In-Source Builds
# ═══════════════════════════════════════════════════════════════════════════
# In-source builds pollute the source tree and can cause issues with git.
# Always use out-of-source builds: cmake -S . -B build && cd build && make
# ═══════════════════════════════════════════════════════════════════════════
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(FATAL_ERROR
    "\n"
    "❌ FATAL: In-source builds are not allowed!\n"
    "\n"
    "You are attempting to build in the source directory:\n"
    "  ${CMAKE_SOURCE_DIR}\n"
    "\n"
    "This would pollute the source tree with build artifacts.\n"
    "\n"
    "Please use an out-of-source build:\n"
    "  rm -f CMakeCache.txt\n"
    "  rm -rf CMakeFiles/\n"
    "  cmake -S . -B build\n"
    "  cd build\n"
    "  make\n"
    "\n"
    "Or use the hermetic build script:\n"
    "  ./scripts/hermetic-build.sh <target>\n"
    "\n"
  )
endif()

# Guardrail: production code must not depend on the legacy mempool path.
add_custom_target(check_no_legacy_mempool_prod
  COMMAND ${CMAKE_SOURCE_DIR}/tools/check_no_legacy_mempool_prod.sh
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
  COMMENT "Checking production tree for legacy mempool references"
)

# Guardrail: OpenSSL 3.x deprecates its low-level incremental SHA-256 API.
# First-party code uses dinero::crypto::CSHA256 (or supported one-shot APIs)
# instead, so a future reintroduction must fail the normal daemon build.
add_custom_target(check_no_deprecated_openssl_sha256
  COMMAND ${CMAKE_SOURCE_DIR}/tools/check_no_deprecated_openssl_sha256.sh
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
  COMMENT "Checking first-party code for deprecated OpenSSL SHA-256 APIs"
)

# Guardrail: OpenSSL 3.x also deprecates the stateful HMAC_CTX API.
# Supported one-shot HMAC or EVP_MAC must be used instead.
add_custom_target(check_no_deprecated_openssl_hmac
  COMMAND ${CMAKE_SOURCE_DIR}/tools/check_no_deprecated_openssl_hmac.sh
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
  COMMENT "Checking first-party code for deprecated OpenSSL HMAC APIs"
)

# ═══════════════════════════════════════════════════════════════════════════
# Hermetic Build Detection
# ═══════════════════════════════════════════════════════════════════════════
# DEV MODE (default): Fast iteration, normal cmake/make
# HERMETIC MODE: Deterministic validation, use ./scripts/hermetic-build.sh
#
# Hermetic builds are RECOMMENDED for releases but not required for development.
# ═══════════════════════════════════════════════════════════════════════════

if(NOT DEFINED ENV{SOURCE_DATE_EPOCH})
  message(WARNING
    "\n"
    "⚠️  DEV MODE: Not a hermetic build\n"
    "   For release validation, use: ./scripts/hermetic-build.sh <target>\n"
  )
  set(HERMETIC_BUILD OFF)
else()
  message(STATUS "🔒 Hermetic build: SOURCE_DATE_EPOCH = $ENV{SOURCE_DATE_EPOCH}")
  set(HERMETIC_BUILD ON)
endif()

option(DINERO_REPRODUCIBLE_BUILD
  "Normalize build paths, timestamps, archives, and linker metadata"
  ${HERMETIC_BUILD})
if(DINERO_REPRODUCIBLE_BUILD)
  if(NOT DEFINED ENV{SOURCE_DATE_EPOCH} OR "$ENV{SOURCE_DATE_EPOCH}" STREQUAL "")
    message(FATAL_ERROR
      "DINERO_REPRODUCIBLE_BUILD=ON requires SOURCE_DATE_EPOCH. "
      "Use the timestamp of the commit being built.")
  endif()
  include(${CMAKE_SOURCE_DIR}/cmake/ReproducibleBuild.cmake)
  dinero_enable_reproducible_build()
endif()

# SQLite's last-resort development schema lookup is compiled into dinero_core.
# An absolute checkout root is useful in ordinary developer builds, but it is
# runtime data rather than compiler-generated path metadata and therefore is
# not rewritten by -ffile-prefix-map. Use the stable repository-relative
# fallback for independently reproducible builds.
set(DINERO_RUNTIME_SOURCE_DIR "${CMAKE_SOURCE_DIR}")
if(DINERO_REPRODUCIBLE_BUILD)
  set(DINERO_RUNTIME_SOURCE_DIR ".")
endif()

# Add cmake modules directory to module path
list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")

# Modern CMake policies. CMP0144 (upper-case <PACKAGENAME>_ROOT variables)
# was added in CMake 3.27; Ubuntu 22.04 ships 3.22, so guard the SET behind
# a POLICY-exists check or older systems hard-fail at configure time.
if(POLICY CMP0144)
  cmake_policy(SET CMP0144 NEW)  # Use upper-case <PACKAGENAME>_ROOT variables
endif()

# Authoritative first-party C++ language contract. Subprojects that can also
# build standalone repeat this policy in their own top-level CMakeLists.txt.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Windows compatibility — must be before any target definitions
if(WIN32)
  add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
  # secp256k1.h declares functions with __declspec(dllimport) on Windows
  # unless SECP256K1_STATIC is defined. We link against the static
  # libsecp256k1.a built in third_party/secp256k1-zkp; without this define,
  # consumers (dinero_crypto, etc.) emit `__imp_secp256k1_*` references
  # that the static archive can't resolve. See third_party/secp256k1-zkp/
  # include/secp256k1.h around the SECP256K1_API macro definition.
  add_compile_definitions(SECP256K1_STATIC)
  # Windows CRT includes threading — no separate pthread library needed.
  # Create an empty interface target so all target_link_libraries(... pthread) calls resolve.
  add_library(pthread INTERFACE)

  # Enable the .rc compiler at root scope so any target (daemon binaries
  # here, dinero-qt under qt/) can attach a VS_VERSION_INFO resource via
  # dinero_attach_win32_versioninfo() below.
  enable_language(RC)
endif()

if(ANDROID)
  # Bionic provides pthread APIs in libc; there is no separate libpthread.
  add_library(pthread INTERFACE)
endif()

# Release tag for Windows file-properties / About dialog metadata.
# PROJECT_VERSION carries semver only ("8.0.0"); rc/preview suffixes live
# in this variable. Override per cut at configure time:
#   cmake -S . -B build -DDINERO_RELEASE_TAG=8.0.0-rc2 ...
# Defaults to PROJECT_VERSION so unflagged dev builds never embed an
# empty string. Promoted to CACHE here so qt/ and daemon targets see the
# same value.
if(NOT DEFINED DINERO_RELEASE_TAG OR "${DINERO_RELEASE_TAG}" STREQUAL "")
  set(DINERO_RELEASE_TAG "${PROJECT_VERSION}"
      CACHE STRING "User-visible release tag (e.g. 8.0.0-rc2)")
endif()

# Helper: attach a VS_VERSION_INFO resource to a Windows executable so
# Explorer Properties -> Details shows version/company/component fields.
# No-op on non-Windows. Pass a human description for the FileDescription
# field (shown in Task Manager and right-click Properties).
function(dinero_attach_win32_versioninfo target description)
  if(NOT WIN32)
    return()
  endif()
  # Respect set_target_properties(... OUTPUT_NAME ...) so InternalName and
  # OriginalFilename match the actual .exe on disk (e.g. dinero-solo-miner-cli
  # ships as dinero-solo-miner.exe).
  get_target_property(_outname ${target} OUTPUT_NAME)
  if(NOT _outname OR "${_outname}" STREQUAL "_outname-NOTFOUND")
    set(_outname "${target}")
  endif()
  set(DINERO_VI_FILEVERSION
      "${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0")
  set(DINERO_VI_PRODUCTVERSION "${DINERO_VI_FILEVERSION}")
  set(DINERO_VI_VERSION_STRING "${DINERO_RELEASE_TAG}")
  set(DINERO_VI_DESCRIPTION    "${description}")
  set(DINERO_VI_INTERNAL_NAME  "${_outname}")
  set(DINERO_VI_ORIGINAL_FILENAME "${_outname}.exe")
  set(_gen "${CMAKE_CURRENT_BINARY_DIR}/${target}_version_info.rc")
  configure_file(
    "${CMAKE_SOURCE_DIR}/cmake/dinero_version_info.rc.in"
    "${_gen}"
    @ONLY
  )
  target_sources(${target} PRIVATE "${_gen}")
  # Every program that gets version info is a shipped program, so it also
  # gets the UTF-8 code page.
  dinero_attach_win32_utf8_manifest(${target})
endfunction()

# Helper: run a Windows executable with UTF-8 as its code page, so command
# line arguments, environment variables and narrow-string paths with
# non-English letters (a data folder under the user's profile folder) reach
# it intact. See cmake/dinero_utf8.manifest. MSVC merges a .manifest source
# into the linker's own manifest; other Windows toolchains are left as they
# are (the release builds use MSVC).
function(dinero_attach_win32_utf8_manifest target)
  if(WIN32 AND MSVC)
    target_sources(${target} PRIVATE "${CMAKE_SOURCE_DIR}/cmake/dinero_utf8.manifest")
  endif()
endfunction()

# Fail configuration if first-party CMake files reintroduce an older language
# mode. Vendored projects under third_party/ own their toolchain contracts and
# are deliberately excluded.
add_custom_target(check_first_party_cxx20
  COMMAND ${CMAKE_SOURCE_DIR}/tools/check_first_party_cxx20.sh
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
  COMMENT "Checking strict C++20 policy for first-party targets"
)

find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND AND CMAKE_EXPORT_COMPILE_COMMANDS)
  add_custom_target(check_first_party_compile_commands_cxx20
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/check_compile_commands_cxx20.py
            ${CMAKE_BINARY_DIR}/compile_commands.json
            --source-root ${CMAKE_SOURCE_DIR}
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    COMMENT "Checking generated first-party compile commands for strict C++20"
  )
endif()

# Build options and mode switches live in cmake/.
include(cmake/BuildOptions.cmake)

# Platform defaults, global include policy, and build timestamp setup.
include(cmake/PlatformConfig.cmake)

find_package(Threads REQUIRED)

# Optional UPnP/NAT-PMP P2P port mapping dependency target.
include(cmake/PortMapping.cmake)

# Git/build provenance and generated version_config.h.
include(cmake/VersionMetadata.cmake)

# Fixed seed header regeneration target.
include(cmake/SeedGeneration.cmake)

# Third-party dependency setup lives in cmake/ThirdParty.cmake.
# Keep this as include() so helper functions and imported targets remain root-scoped.
include(cmake/ThirdParty.cmake)
# Vendored static libcurl (MSVC) — must precede any curl consumer subdirectory.
include(cmake/VendoredCurl.cmake)
include(cmake/VendorNgtcp2.cmake)
# Release lanes fail here if UPnP/NAT-PMP/QUIC/QUIC TLS did not make it in.
include(cmake/RequireReachabilityStack.cmake)
dinero_require_reachability_stack()

# V7 PQ façade + bench + round-trip tests. Requires OpenSSL::Crypto
# (pq_derivation.cpp uses HMAC-SHA256). Works with BOTH system and
# vendored OpenSSL — moved here from the vendored-only branch so Linux
# servers using USE_SYSTEM_OPENSSL=ON can build dinero_pq.
add_subdirectory(src/consensus/pq EXCLUDE_FROM_ALL)   # dinero_pq lib
add_subdirectory(tools/pq_bench   EXCLUDE_FROM_ALL)   # bench + tests
add_subdirectory(src/consensus/shielded EXCLUDE_FROM_ALL)  # dinero_shielded: commitment tree, nullifiers, validation

# Address codecs are shared by wallet and daemon code. Keep them below both
# layers so static-library link order cannot create a wallet <-> core cycle.
add_library(dinero_address_encoding STATIC
  src/daemon/bech32_decode.cpp
  src/daemon/bech32_encoder.cpp
  src/wallet/p2mr_address.cpp
)
target_include_directories(dinero_address_encoding PUBLIC
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/src
)
# Task 2.7: declare the consensus dependency its sources already use.
target_link_libraries(dinero_address_encoding PUBLIC dinero_consensus)

# Hardware wallet mock signing guard.
include(cmake/HardwareWalletMock.cmake)

# gRPC/protobuf generation and optional daemon transport support.
include(cmake/GrpcProtobuf.cmake)

# Lightning Network Core (unified dependency module)
# Provides: libwally-core, secp256k1-zkp, blake3
# See: LIGHTNING_VENDOR_QUICKSTART.md for installation
add_subdirectory(third_party/lightning_core)

# NOTE: secp256k1 is now built directly from third_party/secp256k1
# No alias needed - the real library target is available as 'secp256k1'

# ═══════════════════════════════════════════════════════════════════════════
# BULLETPROOFS FFI (Dalek Bulletproofs via Rust FFI)
# ═══════════════════════════════════════════════════════════════════════════

# Bulletproofs FFI Library - Rust implementation of Dalek Bulletproofs
# This provides production-grade range proofs for shielded proof support
set(BP_FFI_DIR "${CMAKE_SOURCE_DIR}/third_party/bulletproofs_ffi")

# Cross-arch macOS build (e.g. x86_64 on Apple Silicon): cargo emits to a
# target-triple subdir (target/<triple>/release) and must be invoked with
# --target, otherwise it builds for the host arch and the link fails.
#
# Every Apple case now gets an EXPLICIT triple (previously iOS device/
# simulator and native-arch macOS left this empty, silently building
# bulletproofs_ffi for the host's own native target with no --target flag
# at all). This is required for the RUSTFLAGS-scoping fix below:
# CARGO_TARGET_<TRIPLE>_RUSTFLAGS only takes effect for a build that is
# actually invoked with --target <that triple>; without an explicit
# target, there is nothing concrete to scope against.
set(BP_FFI_CARGO_TARGET "")
if(ANDROID)
    if(ANDROID_ABI STREQUAL "arm64-v8a")
        set(BP_FFI_CARGO_TARGET "aarch64-linux-android")
    elseif(ANDROID_ABI STREQUAL "x86_64")
        set(BP_FFI_CARGO_TARGET "x86_64-linux-android")
    else()
        message(FATAL_ERROR "Unsupported Android ABI for Bulletproofs FFI: ${ANDROID_ABI}")
    endif()
elseif(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    if(IOS_PLATFORM STREQUAL "SIMULATOR")
        set(BP_FFI_CARGO_TARGET "aarch64-apple-ios-sim")
    else()
        set(BP_FFI_CARGO_TARGET "aarch64-apple-ios")
    endif()
elseif(APPLE AND CMAKE_OSX_ARCHITECTURES STREQUAL "arm64")
    # Honor the requested slice in both cross-build directions, including
    # the arm64 XCFramework slice built on Intel or under Rosetta.
    set(BP_FFI_CARGO_TARGET "aarch64-apple-darwin")
elseif(APPLE AND CMAKE_OSX_ARCHITECTURES STREQUAL "x86_64")
    set(BP_FFI_CARGO_TARGET "x86_64-apple-darwin")
elseif(APPLE)
    if(CMAKE_HOST_SYSTEM_PROCESSOR STREQUAL "x86_64")
        set(BP_FFI_CARGO_TARGET "x86_64-apple-darwin")
    else()
        set(BP_FFI_CARGO_TARGET "aarch64-apple-darwin")
    endif()
endif()

# Determine library extension based on platform
if(ANDROID)
    set(BP_FFI_LIB "${BP_FFI_DIR}/target/${BP_FFI_CARGO_TARGET}/release/libbulletproofs_ffi.a")
elseif(APPLE)
    if(BP_FFI_CARGO_TARGET)
        set(BP_FFI_LIB "${BP_FFI_DIR}/target/${BP_FFI_CARGO_TARGET}/release/libbulletproofs_ffi.a")
    else()
        set(BP_FFI_LIB "${BP_FFI_DIR}/target/release/libbulletproofs_ffi.a")
    endif()
elseif(WIN32)
    set(BP_FFI_LIB "${BP_FFI_DIR}/target/release/bulletproofs_ffi.lib")
else()
    set(BP_FFI_LIB "${BP_FFI_DIR}/target/release/libbulletproofs_ffi.a")
endif()

# Check if cargo is available (Rust toolchain)
# Search in standard cargo install locations (portable across all users)
find_program(CARGO_EXECUTABLE cargo HINTS "$ENV{HOME}/.cargo/bin")

if(CARGO_EXECUTABLE)
    set(BP_FFI_TOOLCHAIN_ARG "")
    set(BP_FFI_RUNTIME_ENV "")
    if(DINERO_BUILD_ORCHARD_BACKEND)
        # Both Rust staticlibs enter one native image. LTO-folding an abort
        # runtime into Bulletproofs' FFI object conflicts with Orchard's unwind
        # runtime on Android. Use the same pinned compiler/runtime, with std
        # remaining separate archive members for normal symbol extraction.
        file(STRINGS "${CMAKE_SOURCE_DIR}/rust/orchard_backend/rust-toolchain.toml"
            BP_ORCHARD_TOOLCHAIN REGEX "^channel =")
        string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" BP_ORCHARD_TOOLCHAIN "${BP_ORCHARD_TOOLCHAIN}")
        set(BP_FFI_TOOLCHAIN_ARG "+${BP_ORCHARD_TOOLCHAIN}")
        set(BP_FFI_RUNTIME_ENV CARGO_PROFILE_RELEASE_PANIC=unwind
            CARGO_PROFILE_RELEASE_LTO=false CARGO_PROFILE_RELEASE_CODEGEN_UNITS=16)
    endif()
    set(BP_FFI_BUILD_COMMAND ${CMAKE_COMMAND} -E env ${BP_FFI_RUNTIME_ENV}
        "${CARGO_EXECUTABLE}" ${BP_FFI_TOOLCHAIN_ARG} build --release)

    if(ANDROID)
        string(TOUPPER "${BP_FFI_CARGO_TARGET}" BP_TARGET_ENV)
        string(REPLACE "-" "_" BP_TARGET_ENV "${BP_TARGET_ENV}")
        set(BP_FFI_BUILD_COMMAND
            ${CMAKE_COMMAND} -E env
            ${BP_FFI_RUNTIME_ENV}
            "CARGO_TARGET_${BP_TARGET_ENV}_LINKER=${CMAKE_C_COMPILER}"
            "CARGO_TARGET_${BP_TARGET_ENV}_RUSTFLAGS=-C link-arg=--target=${CMAKE_C_COMPILER_TARGET} -C link-arg=--sysroot=${CMAKE_SYSROOT}"
            "CC_${BP_FFI_CARGO_TARGET}=${CMAKE_C_COMPILER}"
            "AR_${BP_FFI_CARGO_TARGET}=${CMAKE_AR}"
            "CFLAGS_${BP_FFI_CARGO_TARGET}=--target=${CMAKE_C_COMPILER_TARGET} --sysroot=${CMAKE_SYSROOT}"
            "${CARGO_EXECUTABLE}" ${BP_FFI_TOOLCHAIN_ARG} build --release --target "${BP_FFI_CARGO_TARGET}"
        )
        message(STATUS "   Bulletproofs FFI Android cargo target: ${BP_FFI_CARGO_TARGET}")
    elseif(APPLE)
        # ROOT CAUSE (was): a blanket RUSTFLAGS/CFLAGS/LDFLAGS/
        # MACOSX_DEPLOYMENT_TARGET set as plain env vars applies to EVERY
        # rustc/cc invocation cargo makes for this build — including
        # proc-macro crates (zeroize_derive, serde_derive, thiserror-impl)
        # and build scripts, which ALWAYS compile for the HOST toolchain
        # regardless of --target. Proc-macros are themselves linked dylibs;
        # forcing an unrelated cross-target's -mmacosx-version-min (or, for
        # an iOS build, a macOS flag on what should be an iOS-min value)
        # into that link corrupted the resulting dylib intermittently
        # (observed: "can't find crate for zeroize_derive", traced to a
        # mis-aligned Mach-O LINKEDIT string pool). CFLAGS/LDFLAGS/
        # MACOSX_DEPLOYMENT_TARGET as plain env vars are exactly as global.
        #
        # FIX: use Cargo's own per-target scoping instead of blanket vars.
        # CARGO_TARGET_<TRIPLE>_RUSTFLAGS (see Cargo's environment-variables
        # reference) applies ONLY to units actually compiled for that named
        # target — proc-macros/build scripts are tracked as host units and
        # never receive it, by design, independent of whether the target
        # triple happens to equal the host's own. CFLAGS/LDFLAGS use the
        # `cc` crate's own per-target lookup (`<VAR>_<exact-triple>` is the
        # first form it checks) for the same reason. Nothing is exported
        # under the plain (unscoped) names, so host-side compilation sees
        # none of this. Verified: 5 consecutive clean `cargo clean && cmake
        # --build` cycles for the iOS device target with no CARGO_EXECUTABLE
        # wrapper needed (previously intermittent, ~1-in-3 to ~1-in-2 failure
        # rate observed before this fix).
        if(NOT BP_FFI_CARGO_TARGET)
            message(FATAL_ERROR "Bulletproofs FFI: no cargo target triple resolved for this Apple build; "
                "the RUSTFLAGS-scoping fix below requires one. See the BP_FFI_CARGO_TARGET selection above.")
        endif()
        string(TOUPPER "${BP_FFI_CARGO_TARGET}" BP_TARGET_UPPER)
        string(REPLACE "-" "_" BP_TARGET_ENV "${BP_TARGET_UPPER}")

        if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
            set(BP_VERSION_MIN_FLAG "-mios-version-min=${CMAKE_OSX_DEPLOYMENT_TARGET}")
        else()
            set(BP_VERSION_MIN_FLAG "-mmacosx-version-min=${CMAKE_OSX_DEPLOYMENT_TARGET}")
        endif()

        set(BP_FFI_BUILD_COMMAND
            ${CMAKE_COMMAND} -E env
            ${BP_FFI_RUNTIME_ENV}
            "CARGO_TARGET_${BP_TARGET_ENV}_RUSTFLAGS=-C link-arg=${BP_VERSION_MIN_FLAG}"
            "CFLAGS_${BP_FFI_CARGO_TARGET}=${BP_VERSION_MIN_FLAG}"
            "LDFLAGS_${BP_FFI_CARGO_TARGET}=${BP_VERSION_MIN_FLAG}"
            "${CARGO_EXECUTABLE}" ${BP_FFI_TOOLCHAIN_ARG} build --release --target "${BP_FFI_CARGO_TARGET}"
        )

        message(STATUS "   Bulletproofs FFI Apple target: ${BP_FFI_CARGO_TARGET} (deployment target: ${CMAKE_OSX_DEPLOYMENT_TARGET})")
    endif()

    # Add build target for Rust library
    add_custom_target(build_bulletproofs_ffi
        COMMAND ${BP_FFI_BUILD_COMMAND}
        WORKING_DIRECTORY "${BP_FFI_DIR}"
        COMMENT "Building Bulletproofs FFI library (Rust)..."
        BYPRODUCTS "${BP_FFI_LIB}"
    )

    # Import as static library
    add_library(bulletproofs_ffi STATIC IMPORTED)
    set_target_properties(bulletproofs_ffi PROPERTIES
        IMPORTED_LOCATION "${BP_FFI_LIB}"
    )

    # Ensure the Rust library is built before dinerod
    add_dependencies(bulletproofs_ffi build_bulletproofs_ffi)

    message(STATUS "✅ Bulletproofs FFI: ENABLED (Dalek via Rust)")
    message(STATUS "   Library: ${BP_FFI_LIB}")
else()
    message(WARNING "⚠️  Bulletproofs FFI: DISABLED (cargo not found)")
    message(WARNING "   To enable: Install Rust from https://rustup.rs/")
    message(WARNING "   Then run: cd third_party/bulletproofs_ffi && cargo build --release")

    # Create a dummy target so build doesn't fail
    add_library(bulletproofs_ffi INTERFACE)
endif()

# ═══════════════════════════════════════════════════════════════════════════
# ZERO-KNOWLEDGE PRIVACY (Confidential Transactions)
# ═══════════════════════════════════════════════════════════════════════════

option(ENABLE_ZK "Enable zero-knowledge proof features" ON)

if(ENABLE_ZK)
    message(STATUS "━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━")
    message(STATUS "Zero-Knowledge Privacy: ENABLED")
    message(STATUS "━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━")

    # ZK privacy library (Pedersen commitments + Bulletproofs + Ring Signatures)
    add_library(dinero_zk STATIC
        src/zk/zkvm/scalar.cpp
        src/zk/zkvm/secp256k1_msm_cpu.cpp
        src/zk/zkvm/r1cs.cpp
        src/zk/zkvm/ipa.cpp
        src/zk/zkvm/hyrax.cpp
        src/zk/zkvm/gadgets.cpp
        src/zk/zkvm/r1cs_ipa.cpp
        src/zk/zkvm/r1cs_spartan.cpp
        src/zk/zkvm/poseidon_gadget.cpp
        src/zk/zkvm/sha256_gadget.cpp
        src/zk/zkvm/secp256k1_fe_gadget.cpp
        src/zk/zkvm/ec_gadget.cpp
        src/zk/zkvm/schnorr_gadget.cpp
    )

    target_include_directories(dinero_zk PUBLIC
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/third_party/secp256k1-zkp/include
    )

    target_link_libraries(dinero_zk PUBLIC
        secp256k1_zkp          # ElementsProject/secp256k1-zkp (Pedersen + Bulletproofs)
        lightning_core_static  # Uses secp256k1-zkp for Pedersen + Bulletproofs!
        OpenSSL::Crypto        # For secure random (RAND_bytes)
    )
    target_link_libraries(dinero_zk PRIVATE
        dinero_crypto          # CSHA256 transcript and Fiat-Shamir hashing
    )

    target_compile_definitions(dinero_zk PUBLIC
        HAVE_ZK_PRIVACY
        HAVE_CONFIDENTIAL_TX
    )

    message(STATUS "  ✅ secp256k1-zkp      (Pedersen commitments + Bulletproofs)")
    message(STATUS "  ✅ libwally-core      (PSBT wrapper for proofs)")
    message(STATUS "  ✅ OpenSSL            (Secure random generation)")
    message(STATUS "")
    message(STATUS "  🔒 Features:")
    message(STATUS "     - Confidential amounts (Pedersen commitments)")
    message(STATUS "     - Range proofs (Bulletproofs)")
    message(STATUS "     - Hidden balances (~5KB overhead per output)")
    message(STATUS "")
endif()

# GPU mining target wiring.
include(src/mining/gpu/CMakeLists.txt)

# Create version macros for main.cpp
set(PROJECT_VERSION "\"${PROJECT_VERSION}\"")
set(GIT_HASH "\"${GIT_HASH}\"")
set(BUILD_TIME "\"${BUILD_TIME}\"")

# Logger: its own static library so every target that logs declares it
# instead of compiling src/common/logger.cpp into itself.
add_library(dinero_logging STATIC src/common/logger.cpp)
target_include_directories(dinero_logging PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_compile_features(dinero_logging PUBLIC cxx_std_20)

# SQLite open helper: one shared static library, so wallet and chainstate
# link it instead of compiling src/sqlite_open.cpp into themselves.
add_library(dinero_sqlite STATIC src/sqlite_open.cpp)
target_include_directories(dinero_sqlite PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_compile_features(dinero_sqlite PUBLIC cxx_std_20)
target_link_libraries(dinero_sqlite PUBLIC sqlite3)

# Core crypto library (minimal, vendored crypto)
add_library(dinero_crypto STATIC
  src/crypto/sha256.cpp
  src/crypto/ripemd160_standalone.cpp
  # NOTE: src/crypto/params_stub.cpp intentionally NOT compiled here.
  # The stub provides a fallback dinero::detail::ParamsImpl() for
  # hypothetical lightweight builds that link dinero_crypto without
  # dinero_consensus. Compiling it into dinero_crypto unconditionally
  # caused LNK2005 multiply-defined ParamsImpl on MSVC whenever
  # dinero_consensus was also in the link line and CMake's transitive
  # expansion ordered dinero_crypto.lib before dinero_consensus.lib --
  # because the WEAK_SYMBOL macro expands to nothing on MSVC and there
  # is no portable C++ weak-function mechanism. No current target needs
  # the stub: every Params() caller (hd_wallet.cpp) lives in
  # dinero_wallet, which PUBLIC-deps dinero_consensus and therefore
  # gets the real chainparams_impl.cpp definition. If a future
  # lightweight HDWallet target ever wants Params() without
  # dinero_consensus, it should add src/crypto/params_stub.cpp to
  # its OWN sources -- not re-introduce it here.
  src/crypto/bip39.cpp
  src/crypto/bip32_slip132.cpp
  src/crypto/hd_keychain.cpp
  src/crypto/extended_pubkey.cpp
  src/crypto/base58.cpp
  src/crypto/hash.cpp
  src/common/sha256d.cpp              # Dinero::Common::sha256 (used by hash.cpp)
  src/core/crypto/ripemd160.cpp
  src/core/crypto/dinero_crypto_minimal.cpp
  external/bech32/bech32.cpp
  src/crypto/sha256_simd.cpp
  src/crypto/sha256_neon.cpp
  src/crypto/sha256_arm_shani.cpp
  src/crypto/sha256_arm_shani_wrapper.cpp
  src/crypto/encrypted_key.cpp  # Phase W.1.1: Encrypted key utilities (ParseBase64, SecureZero)
  src/crypto/decrypt_encrypted_key.cpp  # Phase W.1.1: Encrypted key decryption
  src/crypto/pbkdf2.cpp
)

# Enable ARM Crypto Extensions on ARM64 platforms
if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64|ARM64" AND NOT CMAKE_OSX_ARCHITECTURES MATCHES "x86_64")
    if(APPLE)
        target_compile_options(dinero_crypto PRIVATE -march=armv8-a+crypto)
        target_compile_definitions(dinero_crypto PRIVATE ENABLE_ARM_SHANI)
        message(STATUS "  ⚡ ARM SHA Extensions enabled (hardware acceleration)")
    endif()
endif()

target_include_directories(dinero_crypto PUBLIC
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/third_party
  ${CMAKE_SOURCE_DIR}/external
)

# dinero_crypto compiles EVP, HMAC, RAND, and legacy hash wrappers directly.
# Declare the dependency on the target so its configured headers and static
# archive travel together; a source-tree header copy must never supply this
# dependency implicitly.
target_link_libraries(dinero_crypto PUBLIC OpenSSL::Crypto dinero_logging secp256k1)  # hd_keychain, extended_pubkey, dinero_crypto_minimal call secp256k1_*

# macOS Security framework is required because dinero_crypto_minimal.cpp
# calls SecRandomCopyBytes (Apple's CSPRNG). Declared INTERFACE so every
# downstream target that links dinero_crypto (test executables, tools,
# etc.) inherits the framework automatically — no per-target inline
# "-framework Security" needed. Mirrors the pattern at
# cmake/StaticSecp256k1.cmake:46. Linux/Windows ignore this branch.
if(APPLE)
  target_link_libraries(dinero_crypto INTERFACE "-framework Security")
endif()

# Stateless BIP32 key derivation is shared by wallet, shielded, NodeCore, and
# Lightning code. Keep it below those consumers so no higher-level library has
# to own the implementation or introduce a static-library dependency cycle.
add_library(dinero_bip32 STATIC
  src/wallet/bip32_deriver.cpp
)
target_include_directories(dinero_bip32 PUBLIC
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/third_party/secp256k1-zkp/include
)
target_link_libraries(dinero_bip32 PUBLIC
  dinero_crypto
  secp256k1
  OpenSSL::Crypto
)

# dinero_shielded is declared before the foundational crypto targets so its
# sources can be consumed throughout the tree. Complete this lower-level
# dependency after dinero_bip32 exists.
target_link_libraries(dinero_shielded PRIVATE dinero_bip32)

# ═══════════════════════════════════════════════════════════════════════════
# Transaction Primitives Library (Phase 2: Lightning Wallet Detachment)
# ═══════════════════════════════════════════════════════════════════════════
# Pure stateless transaction and cryptographic primitives.
# Shared by both dinerod (wallet) and lightningd (off-chain).
# NO wallet state, NO database access, NO coin selection.
add_library(dinero_tx_primitives STATIC
  src/primitives/transaction.cpp       # Transaction serialization, txid/wtxid
  src/primitives/schnorr_signer.cpp    # BIP-340 Schnorr signatures
  src/primitives/taproot_tx_signer.cpp # BIP-341 Taproot signing
  src/primitives/hash_domains.cpp      # Phase M.3: Semantic hash domains
)

target_include_directories(dinero_tx_primitives PUBLIC
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_SOURCE_DIR}/include/wallet  # For transaction.h
)

target_link_libraries(dinero_tx_primitives PUBLIC
  dinero_crypto          # For SHA256 hashing
  secp256k1              # For Schnorr/Taproot crypto
  OpenSSL::Crypto        # For randomness
)

add_subdirectory(src/wallet)
add_subdirectory(src/shielded_prover_kit EXCLUDE_FROM_ALL)

# Lightning Key Derivation (always built - used by wallet to provide keys to Lightning)
# This is separate from the Lightning daemon and from wallet UTXOs.
# Keys derived here are PROTOCOL KEYS, not on-chain wallet keys.
add_library(dinero_lightning_keys STATIC
  src/lightning/keys/lightning_key_deriver.cpp
)
target_include_directories(dinero_lightning_keys PUBLIC
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/vendor/include
)
target_link_libraries(dinero_lightning_keys PUBLIC
  dinero_bip32       # BIP32Deriver
  secp256k1          # Public key derivation
  OpenSSL::Crypto    # HMAC, OPENSSL_cleanse
)

# Lightning Network library (Layer 3, off-chain - NOT required for consensus)
# Disabled during genesis to ensure clean, deterministic chain birth
if(ENABLE_LIGHTNING)
  add_library(dinero_lightning STATIC
    src/lightning/lightning_crypto.cpp
    src/lightning/crypto_utils.cpp
    src/lightning/secp256k1_utils.cpp
    # src/lightning/lightning_wallet.cpp  # Phase 3: Disabled - dead code, predates gRPC architecture
    src/lightning/channel_manager.cpp
    src/lightning/channel_manager_core.cpp        # Phase 7: L2 pure state machine
    src/lightning/channel_utxo_lock_manager.cpp   # Phase 35: UTXO locking (Bitcoin+Lightning safety)
    src/lightning/production_chain_oracle.cpp     # L1→L2 chain queries
    src/lightning/production_wallet_oracle.cpp    # L1→L2 wallet queries
    src/lightning/production_funding_service.cpp  # L1→L2 funding TX
    src/lightning/production_htlc_sweep_oracle.cpp # Phase 7B: HTLC sweep TX
    src/lightning/production_justice_oracle.cpp    # Phase 7C: Justice TX
    src/lightning/htlc_manager.cpp
    # src/lightning/lightning_db.cpp  # Removed: legacy implementation deleted
    src/lightning/sqlite_lightning_db.cpp
    src/lightning/invoice.cpp
    src/lightning/onion.cpp
    src/lightning/payment_utils.cpp
    # Phase 31: Multi-Asset Lightning Settlement Layer
    src/lightning/asset_channel.cpp
    src/lightning/asset_htlc.cpp
    src/lightning/swap_htlc.cpp
    src/lightning/routing_multiasset.cpp
    # Release Build: Socket-based Lightning IPC (zero dependencies)
    src/lightning/socket_lightning_transport.cpp
  )
  target_include_directories(dinero_lightning PUBLIC
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/third_party/rocksdb/include
    ${CMAKE_SOURCE_DIR}/build/generated/proto  # Phase 3 Commit 1: Proto headers for dinerod::UTXO
  )
  target_link_libraries(dinero_lightning PUBLIC
    # Phase 3 Commit 7: dinero_wallet removed - Lightning uses IWalletAPI interface only ✅
    # Lightning accesses wallet via gRPC (WalletClient → WalletServiceImpl → WalletManager)
    dinero_crypto
    secp256k1
    sqlite3  # Required by sqlite_lightning_db.cpp (sqlite3_open, sqlite3_close, sqlite3_exec)
    lightning_core_static  # Lightning Network dependencies (libwally, secp256k1-zkp, blake3)
    RocksDB::rocksdb
    OpenSSL::SSL
    OpenSSL::Crypto
  )

  # Link proto types only when gRPC is enabled (dev mode)
  if(TARGET dinerod_proto)
    target_link_libraries(dinero_lightning PUBLIC dinerod_proto)
  endif()
endif() # ENABLE_LIGHTNING

# RPC handlers library (includes GUI-compatible handlers)
# V7 post-quantum wallet RPC handlers as their own small library (Task 2.5
# follow-up, Linux qualification fix 2026-11-07): consumers that need ONLY
# these handlers (wallet tests, pq tools) link this instead of the full RPC
# monolith, whose other members pull dinero_core objects that GNU ld cannot
# resolve outside the daemon executable.
add_library(dinero_pq_wallet_handlers STATIC src/rpc/v7_pq_handlers.cpp)
target_include_directories(dinero_pq_wallet_handlers PUBLIC
  ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)
target_compile_features(dinero_pq_wallet_handlers PUBLIC cxx_std_20)
target_link_libraries(dinero_pq_wallet_handlers PUBLIC
  dinero_wallet dinero_pq OpenSSL::Crypto)

add_library(dinero_rpc_handlers STATIC
  src/daemon/rpc/wallet_gui_handlers.cpp
  src/daemon/rpc/wallet_import_handlers.cpp  # Phase W.1.1: Wallet import/rescan (importmnemonic RPC)
  src/core/rpc/wallet_descriptor_rpc_handlers.cpp  # Phase 1: Descriptor wallet RPCs (listdescriptors, getdescriptorinfo, deriveaddresses)
  src/daemon/rpc/encrypted_key_validator.cpp  # Phase W.1.1: Encrypted key validation (used by wallet_import_handlers)
  src/common/log_redactor.cpp  # Phase W.1.1: Log redaction for sensitive data (used by wallet_import_handlers)
  src/daemon/rpc/MiningExtrasHandlers.cpp
  src/rpc/methods_mining_extras.cpp
  src/rpc/methods_mining_extras_vnext.cpp
  src/rpc/methods_mining_vnext.cpp  # Stratum RPC methods (mining.getstratuminfo)
  src/rpc/methods_mining_gpu.cpp  # GPU Mining RPC methods (mining.gpustatus, mining.allowgpu, mining.gpuinfo)
  src/rpc/methods_pool.cpp  # Pool accounting RPC (pool.stats, pool.workers, pool.blocks, pool.payouts)
  src/rpc/address_validation.cpp  # Address encoding/decoding (GetChainParams, EncodeBech32P2WPKH)
  # Legacy RPC implementations (still used by context-aware wrappers)
  src/rpc/methods_market.cpp
  src/rpc/methods_discovery.cpp
  src/rpc/methods_bridge.cpp
  src/rpc/methods_multiasset.cpp
  src/rpc/methods_payment.cpp
  src/rpc/methods_auth.cpp
  $<$<BOOL:${ENABLE_HARDWARE_WALLETS}>:src/rpc/methods_hardware_wallet.cpp>
  src/rpc/methods_descriptor.cpp  # Phase 3C: Descriptor RPC methods
  src/rpc/methods_telemetry.cpp
  src/rpc/methods_daemon_status.cpp  # Daemon readiness contract (getdaemonstatus)
  src/rpc/consensus_rpc_handlers.cpp  # Chain tips, chainwork and reorg introspection
  src/rpc/cpu_stats_rpc.cpp  # Phase E.3.1: CPU stats & resource monitoring
  src/rpc/rpc_init.cpp        # Phase E.3.1: RPC registration (RegisterAllRPCMethods)
  src/rpc/mining_control_rpc.cpp  # Phase Y: CPU miner control (start/stop/getstatus)
  src/rpc/ct_fee_rpc.cpp  # Phase 3: CT fee configuration RPC (ct.setminfee, ct.getfeeconfig, etc.)
  # src/rpc/methods_consensus.cpp  # Disabled: compilation errors with storage namespace
  # src/rpc/methods_silent_payments.cpp  # Disabled: needs wallet integration
  src/rpc/methods_peer_scoring.cpp  # Phase 5D: Peer scoring & DoS protection RPC
  src/rpc/methods_headers_sync.cpp  # Phase 5A: Headers-first sync RPC
  src/rpc/methods_compact_blocks.cpp  # Phase 5B: Compact block relay RPC
  src/rpc/methods_address_manager.cpp  # Phase 5C: Address manager RPC
  src/rpc/methods_rbf_policy.cpp  # Phase 5E: RBF policy RPC
  src/rpc/methods_utreexo.cpp  # Phase 34.2: Utreexo accumulator RPC (getutxoproof, getutreexoroots, etc.)
  src/rpc/methods_utreexo_batch.cpp  # Phase 11a.1: Utreexo batch RPC (getutxoproofs_batch, verifyutxoproofs_batch)
  src/rpc/methods_utreexo_register.cpp  # Phase 11a.1: Utreexo RPC registration
  src/rpc/methods_utreexo_bridge.cpp  # Phase 34.3: Utreexo Bridge API for light clients (utreexo.getproof, getroots, getstate)
  # Liquidity Vault — daemon-side source of truth (Track C).
  src/vault/ledger.cpp
    src/vault/ledger_allocation.cpp
    src/vault/credit_allocation.cpp
  src/vault/ledger_account.cpp
  src/vault/deposit_flow.cpp
  src/vault/reorg_watcher.cpp
  src/vault/withdrawal_queue.cpp
  src/vault/signing_backend.cpp
  src/vault/vault_service.cpp
  src/vault/state_snapshot.cpp
  src/vault/state_validation.cpp
  src/vault/state_store.cpp
  src/vault/wallet_withdrawal_dispatch.cpp
  src/pool/wallet_payment_backend.cpp
  src/pool/canonical_payment.cpp
  src/pool/canonical_block.cpp
  src/vault/ledger_store.cpp
  src/vault/vault_runtime.cpp
  src/vault/wallet_signing_backend.cpp
  src/rpc/methods_vault.cpp
  src/daemon/rpc/websocket_handlers.cpp
  # Service implementations (bridge, payment, auth, etc.)
  src/bridge/fiat_bridge_manager.cpp
  src/bridge/routing_engine.cpp
  src/daemon/arp_manager.cpp
  src/rpc/payment_monitor.cpp
  src/rpc/event_bus.cpp
  src/rpc/token_manager.cpp
  src/rpc/session_manager.cpp
  src/rpc/auth_manager.cpp
  src/contracts/multiasset_escrow_contract.cpp
  src/contracts/multiasset_persistence.cpp
  # Week 2: Context-aware RPC handlers (migration from legacy globals)
  src/rpc/methods_blockchain_context.cpp
  src/rpc/methods_utxoset.cpp
  src/rpc/methods_address_index.cpp
  src/core/rpc/blockchain_rpc_metadata.cpp  # RPC metadata registration
  src/rpc/methods_wallet_context.cpp
  src/rpc/orchard_account_rpc.cpp
  src/rpc/wallet_raw_transaction_rpc.cpp
  src/rpc/methods_swap.cpp  # swap.* RPCs (DIN<->BTC atomic swaps)
  # The swap service lives with the swap RPCs, not in dinero_core: it calls
  # DispatchBoundWalletRequest, which is defined in this library. In
  # dinero_core it was an object with a dependency its library cannot meet;
  # GNU ld pulls it into any program whose other libraries need a libstdc++
  # template it happens to carry, and that program then fails to link.
  src/daemon/services/swap_service.cpp  # DIN<->BTC swaps (off unless swap.enable=1)
  src/rpc/amount_parser.cpp  # Exact DIN/una RPC boundary conversion
  src/rpc/methods_wallet_covenant_profile.cpp  # Regtest-only profile-v1 construction/recovery RPC
  src/rpc/wallet_sync_rpc_handlers.cpp  # Phase W.2.6: Wallet sync UX RPC methods
  src/rpc/wallet_sync_aggregator.cpp  # Phase W.2.6: Single aggregation point for sync status
  src/rpc/ergonomics_rpc_handlers.cpp  # Phase W.3: High-level status aggregation (getnodehealth, getminingreadiness)
  src/rpc/fee_bump_rpc_handlers.cpp  # Phase W.4.4: Fee bump RPC methods (gettxinclusion, gettxbumprecommendation)
  src/rpc/methods_mining_context.cpp  # Phase F.5: Updated for MiningManager v2 + jsoncpp API
  src/rpc/methods_mining_v14.cpp  # v0.14.0.3: BlockAssembler-based mining RPC (getblocktemplate, submitblock)
  src/rpc/methods_mempool_context.cpp
  src/rpc/methods_network_context.cpp
  src/rpc/rpc_dynamic_p2p_handlers.cpp  # dynamic_p2p.observe handler (Task 5)
  src/rpc/rpc_relay_hints_handlers.cpp  # relay_hints.list handler (Phase 2b)
  src/rpc/rpc_seeder_handlers.cpp  # seeder.status/start/stop dashboard lifecycle RPCs
  src/rpc/methods_contract_context.cpp
  src/rpc/methods_economics_context.cpp
  src/rpc/methods_economics_vnext.cpp  # VNext DSL with full metadata (rpc.getcontext, etc.)
  src/rpc/methods_payment_context.cpp
  src/rpc/methods_sync_context.cpp
  src/rpc/methods_auth_context.cpp
  src/rpc/methods_multiasset_context.cpp
  src/rpc/methods_market_context.cpp
  src/rpc/methods_bridge_context.cpp
  src/rpc/methods_discovery_context.cpp
  src/rpc/methods_openrpc.cpp  # OpenRPC schema/introspection RPC (rpc.openrpc, rpc.schema, ...)
  src/rpc/openrpc_generator.cpp
  $<$<BOOL:${ENABLE_HARDWARE_WALLETS}>:src/rpc/methods_hardware_wallet_context.cpp>
  src/rpc/methods_descriptor_context.cpp  # Phase 3C: Context-aware descriptor RPC wrappers
  src/rpc/methods_remaining_context.cpp
  src/rpc/diagnostics_rpc_handlers_context.cpp  # node.info, rpc.methods (Nov 2025)
  src/rpc/logging_rpc_handlers_context.cpp  # logging.setlevel, logging.getlevel (Step C: Dynamic log control)
  src/rpc/logs_rpc_handlers_context.cpp  # logs.recent, logs.services, logs.tail (Unified log aggregator)
  src/rpc/v7_pq_rpc_json.cpp             # Phase 4c.3.1: V7 post-quantum wallet RPC JSON adapters (getnewp2mraddress, listp2mraddresses, signp2mr)
  src/rpc/shielded_rpc_json.cpp          # V7 shielded pool RPCs: wallet.shield, wallet.unshield, wallet.shieldedbalance
  src/dpi/dpi_protocol.cpp               # DPI Phase 1: Payment Intent protocol (serialize, verify, tagged hash)
  src/rpc/dpi_rpc_handlers.cpp           # DPI Phase 1: RPC handlers (createinvoice, payinvoice, verifypackage, checkconflicts)
  # DISABLED: Payroll feature (experimental Lightning-based payroll with ZK privacy)
  # Re-enable behind a CMake flag once core functionality is stable
  # src/database/payroll_db.cpp  # PayrollDB: RocksDB-based payroll storage
  # src/rpc/payroll_rpc.cpp  # payroll.createinvoice, payroll.payall, payroll.report (Private Payroll over Lightning)
  # Week 9: GPU Mining RPC handlers (mining.gpustatus, mining.allowgpu, mining.gpuinfo)
  # Common utilities (thread isolation for Lightning)
  src/common/thread_pool.cpp
  # Phase 7: Lightning Network (channels, HTLCs, routing, payments) - DISABLED FOR GENESIS
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/rpc/methods_lightning.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/lightning_db.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/sqlite_lightning_db.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/lightning_peer.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/channel_manager.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/htlc_manager.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/payment_router.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/commitment_builder.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/lightning_service.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/lightning_wallet.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/lightning_crypto.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/invoice.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/bech32.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/onion.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/onion_error.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/payment_utils.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/gossip_manager.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/watchtower_client.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/lightning_sweep_manager.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/lightning_events.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/lightning_event_manager.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/lightning_websocket_broadcaster.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/lightning_rpc_handlers.cpp>  # Phase 14: RPC endpoints for Lightning event subscriptions
  # Phase 31: Multi-Asset Lightning Settlement Layer - DISABLED FOR GENESIS
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/asset_channel.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/asset_htlc.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/swap_htlc.cpp>
  # $<$<BOOL:${ENABLE_LIGHTNING}>:src/lightning/routing_multiasset.cpp>
  src/daemon/websocket_server.cpp  # Phase 14.4: WebSocket server (needed for broadcast_lightning_event)
  src/daemon/security_hardening.cpp  # Required by websocket_server.cpp
  src/security/auth_scrubber.cpp  # Required by security_hardening.cpp
)
target_include_directories(dinero_rpc_handlers BEFORE PUBLIC
  ${CMAKE_SOURCE_DIR}/third_party/rocksdb/include  # Must come BEFORE system paths to override Homebrew headers
)
target_include_directories(dinero_rpc_handlers PUBLIC
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_SOURCE_DIR}/src/daemon  # For daemon headers (http_rpc_server.h, p2p_manager.h, etc.)
)
target_link_libraries(dinero_rpc_handlers PRIVATE
  dinero_core      # Needed for address_validator.cpp (IsValidDineroAddress)
  dinero_pq_wallet_handlers  # v7_pq_handlers.cpp lives there (Task 2.5 follow-up)
  dinero_wallet
  dinero_crypto
  dinero_pq        # Phase 4c.3.1: V7 post-quantum wallet RPC handlers (v7_pq_handlers.cpp, v7_pq_rpc_json.cpp)
  dinero_shielded  # V7 shielded pool: wallet.shield, wallet.unshield RPCs
  OpenSSL::Crypto  # Phase 4c.3.1: v7_pq_rpc_json.cpp uses OPENSSL_cleanse directly
  # RocksDB::rocksdb removed - was only needed for payroll_db.cpp (now disabled)
)
target_compile_definitions(dinero_rpc_handlers PRIVATE
  DINERO_WALLET_RAW_ORCHARD=$<TARGET_EXISTS:dinero_orchard_backend>
  DINERO_CLI_GIT_SHA=${GIT_HASH}
  DINERO_GIT_COMMIT_FULL="${GIT_HASH_FULL}"
)

# Link ZK library if enabled (for zk.* RPC methods)
if(ENABLE_ZK)
  target_link_libraries(dinero_rpc_handlers PRIVATE dinero_zk)
endif()

# ═══════════════════════════════════════════════════════════════════════════
# dinero_rpc_client — FIREWALL SURFACE for downstream consumers
# ═══════════════════════════════════════════════════════════════════════════
#
# This is the only RPC-client library that targets outside the daemon
# (dinero-cli, dinero-qt, dinero-solo-miner, dinero-wallet-cli, dinero-gpu-miner)
# may link against. It is intentionally minimal: src/rpc_client.cpp plus a
# JSON dependency, no consensus headers, no chain state, no validation, no
# database. A target linking dinero_rpc_client MUST NOT transitively pull
# dinero_consensus, dinero_chainstate, dinero_validation, or any other
# chain-side library.
#
# Why this matters
#   The Qt GUI, miners, and CLI talk to dinerod over JSON-RPC. They are
#   *clients* of the node, not co-residents of its consensus logic.
#   Keeping them on this thin surface means a Qt crash cannot corrupt
#   chain state, a miner bug cannot fork the chain, and consensus
#   refactors don't ripple into the wallet GUI.
#
# How the firewall is enforced
#   target_link_libraries() visibility. dinero_rpc_client PUBLIC-links
#   only jsoncpp_static. Anything richer must be a deliberate amendment
#   here, reviewed against this contract.
#
# The compile-fail probe in tests/build/qt_firewall_test.cmake exists to
# catch regressions — a Qt source file that #includes "validation.h"
# must fail to build. If you weaken this contract, that probe will go
# silent. Don't.
# ═══════════════════════════════════════════════════════════════════════════
add_library(dinero_rpc_client STATIC
  src/rpc_client.cpp
)
target_include_directories(dinero_rpc_client PUBLIC
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/src
)
# Use bundled jsoncpp_static (cross-platform, no Homebrew dependency).
# Do NOT add consensus/chainstate/validation libraries here — see firewall
# contract above.
target_link_libraries(dinero_rpc_client PUBLIC jsoncpp_static)

# Consensus target wiring lives with src/consensus/.
include(src/consensus/CMakeLists.txt)

add_subdirectory(src/storage)

# Mobile and embedded-node FFI target wiring lives with the source dirs.
include(wallet-core/ffi/CMakeLists.txt)
include(src/nodecore/CMakeLists.txt)

# Bridge and mining-pool support target wiring lives with the source dirs.
include(src/network/CMakeLists.txt)
include(src/pool/CMakeLists.txt)

# Live P2P/network source list consumed by dinero_core.
include(src/p2p/CMakeLists.txt)

set(DINERO_CORE_IPC_ORACLE_SOURCES
  src/ipc/oracles/chain_oracle_client.cpp
  src/ipc/oracles/time_oracle_client.cpp
  src/ipc/oracles/transaction_oracle_client.cpp
)

set(DINERO_CORE_METRICS_SOURCES
  src/metrics/metrics_registry.cpp
)

set(DINERO_CORE_POLICY_SOURCES



)

set(DINERO_CORE_ADDRESS_SOURCES
  src/address/addr_codec.cpp
  src/address/addr_types.cpp
)

set(DINERO_CORE_PRIVACY_SOURCES
  src/core/privacy/silent_scanner_manager.cpp
  src/core/privacy/silent_scanner.cpp
)

set(DINERO_CORE_DATABASE_SOURCES
  src/database/sqlite_manager.cpp
  src/daemon/db_meta_utils.cpp
)

set(DINERO_CORE_CRYPTO_UTILITY_SOURCES
  src/crypto/sp_context.cpp
  src/daemon/crypto_utils.cpp
  src/daemon/secure_random.cpp
)

set(DINERO_CORE_WEBSOCKET_SOURCES
  src/daemon/gui_websocket_events.cpp
  src/daemon/ws_subscriptions.cpp
  src/daemon/ws_globals.cpp
)

set(DINERO_CORE_P2P_SERVICE_SOURCES
  src/daemon/services/peer_scoring_service.cpp
  src/daemon/services/headers_sync_service.cpp
  src/daemon/services/compact_block_service.cpp
  src/daemon/services/address_manager_service.cpp
)

set(DINERO_CORE_MINING_TELEMETRY_SOURCES
  src/daemon/mining_events.cpp
  src/daemon/mining_metrics.cpp
)

set(DINERO_CORE_MINING_TEMPLATE_SUPPORT_SOURCES
  src/mining/block_template.cpp
  src/mining/block_assembly_context.cpp
  src/mining/transaction_scorer.cpp
  src/mining/template_delta_tracker.cpp
)

set(DINERO_CORE_DAEMON_EDGE_SERVICE_SOURCES
  src/daemon/services/rbf_policy_service.cpp
  src/daemon/services/block_ingress_service.cpp
  src/daemon/services/prune_service.cpp
)

# ─────────────────────────────────────────────────────────────────────────
# Layer 3: Core Logic Library (Reusable, Testable)
# ─────────────────────────────────────────────────────────────────────────
# This library contains all core business logic that can be tested independently.
# Excludes: main(), RPC server, gRPC server, WebSocket server
# Includes: consensus, mining, mempool, services, metrics, daemon context
include(cmake/MempoolLibrary.cmake)

add_library(dinero_core STATIC
  # Canonical selected-chain maintenance belongs to the core owner, not RPC.
  src/pool/canonical_maintenance.cpp
  src/contracts/contract_signing_package.cpp
  # Daemon context (dependency injection container access)
  src/daemon/daemon_context.cpp
  src/daemon/reopen_candidate_journal.cpp
  src/daemon/p2p_header_parser.cpp
  ${DINERO_CORE_WEBSOCKET_SOURCES}

  # Phase 3a of the shielded reorg invertibility plan
  # (docs/specs/atomic_consensus_persistence_phase3.md). Skeleton
  # only — opt-in via -consensus.atomic_persist=1, default off.
  src/consensus/consensus_write_batch.cpp

  # state_commitment_v1 coinbase encoder/parser. Format only --
  # advisory, no activation height, no consensus enforcement.
  src/consensus/state_commitment.cpp
  # state_commitment_v1 snapshot binding proof (v5 snapshots): merkle branch
  # + DNRS verification chain. Pure policy; enforcement gates on
  # state_commitment_activation_height.
  src/consensus/snapshot_binding.cpp
  src/consensus/assumeutxo_fork_guard.cpp
  src/consensus/block_status_generation.cpp

  # Service wrappers (dependency injection containers)
  src/daemon/services/config_service.cpp
  src/daemon/services/wallet_service.cpp
  src/daemon/services/wallet_service_owner.cpp # Lightweight manager lifetime owner
  src/daemon/runtime_delivery_worker.cpp # Durable wallet/readmission replay worker
  src/daemon/runtime_block_reader.cpp # Historical retained bodies also available without Orchard
  src/daemon/orchard_compact_unavailable.cpp # Explicit refusal when the optional Orchard owner is absent
  src/daemon/runtime_notification_composition.cpp # All declared consumers prepare before commit
  src/daemon/services/chainstate_service.cpp
  src/daemon/services/snapshot_wallet_source.cpp
  src/nodecore/sync_profile_policy.cpp
  src/daemon/sync_stats_recorder.cpp  # Forest checkpoint delta campaign phase 0
  src/daemon/services/assumeutxo_lifecycle.cpp  # AssumeUTXO fatal state machine
  src/daemon/services/assumeutxo_replay.cpp     # AssumeUTXO isolated replay engine
  src/daemon/services/mempool_service.cpp
  src/daemon/services/metrics_service.cpp
  src/daemon/services/p2p_service.cpp

  # Phase D.4 (Dinero Core 1.0) — pure health-check decision logic
  src/daemon/health.cpp
  src/daemon/services/mining_service.cpp
  src/daemon/services/rpc_service.cpp
  ${DINERO_CORE_P2P_SERVICE_SOURCES}
  ${DINERO_CORE_DAEMON_EDGE_SERVICE_SOURCES}

  # Step 5: Interface type implementations (canonical ingress types)
  src/daemon/interfaces/ingress_types.cpp

  # Mining subsystem (Phase C - core logic)
  src/mining/block_assembler.cpp
  ${DINERO_CORE_MINING_TEMPLATE_SUPPORT_SOURCES}
    # CT-specific transaction selection policies
  src/mining/tx_inclusion_analyzer.cpp  # Phase W.4.1: Transaction inclusion analysis (read-only)
  src/mining/mining_manager_v2.cpp
  # src/mining/mining_manager.cpp  # Phase C: Replaced by mining_manager_v2.cpp (ODR violation fix)
  src/mining/miner.cpp
  src/mining/mining_script_override.cpp
  src/mining/midstate_cache.cpp
    # Phase F.5: Address validation for mining RPC
  src/mining/payout_spec.cpp  # Phase C1: Daemon-defined pool payouts
  src/daemon/mining_safety_gates.cpp
  ${DINERO_CORE_MINING_TELEMETRY_SOURCES}
  src/daemon/header_seed_resolver.cpp
  src/daemon/header_metadata_recovery.cpp
  src/daemon/undo_rebuild_orchestrator.cpp  # Offline --rebuild-undo-range orchestrator (commit #4 of post-Apr 30 series)

  # Consensus layer
  src/consensus/reindexer.cpp
  src/consensus/undo.cpp
  src/consensus/header_sync_manager.cpp
  src/consensus/header_chain.cpp
  src/consensus/header_store.cpp
  src/consensus/header_sync.cpp
  src/consensus/header_sync_p2p.cpp
  src/consensus/proof_gossip.cpp
  src/consensus/block_download_scheduler.cpp
  src/consensus/assume_utxo.cpp
  src/consensus/utxo_set_digest.cpp
  src/consensus/parallel_block_validator.cpp
  src/consensus/validation_worker_pool.cpp
  src/consensus/validation_queue.cpp
  src/consensus/block_validation.cpp
  src/consensus/block_index.cpp
  src/consensus/block_index_record.cpp
  src/consensus/block_lifecycle.cpp
  src/consensus/orphan_manager.cpp
  src/consensus/genesis_canonical.cpp  # Phase 3: Genesis hash self-test
  src/consensus/adapters/wallet_utxo_adapter.cpp  # UTXO adapter for wallet integration

  # Mempool

  # Network relay
  src/network/tor_control.cpp
  src/network/tor_runtime_controller.cpp
  src/network/embedded_tor_process.cpp

  # Node-side sync/fee diagnostics (moved from the wallet, Task 6.1)
  src/wallet/wallet_sync_status.cpp
  src/wallet/slow_reason_analyzer.cpp
  src/wallet/wallet_fee_bump_hooks.cpp

  # Common utilities
  src/consensus/global_utxo_set_impl.cpp  # GlobalUTXOSet implementation (moved from consensus, Task 2.3)
  src/common/json_logger.cpp
  src/common/logger_router.cpp
  src/common/config_manager.cpp
  src/util/ser.cpp  # Compact size varint serialization

  # Metrics
  ${DINERO_CORE_METRICS_SOURCES}

  ${DINERO_CORE_P2P_SOURCES}

  # Policy layer
  ${DINERO_CORE_POLICY_SOURCES}

  # Address handling
  ${DINERO_CORE_ADDRESS_SOURCES}

  # Wallet core logic
  src/wallet/wallet_worker.cpp
  src/daemon/hd_wallet_manager.cpp
  src/daemon/wallet_crypto.cpp
  src/wallet/psbt.cpp  # PSBT helpers (Phase 2 Step 4: export for tests)

  # Crypto utilities
  ${DINERO_CORE_CRYPTO_UTILITY_SOURCES}

  # RPC registry (logic only, not server)
  src/rpc/rpc_registry.cpp

  # Database utilities
  ${DINERO_CORE_DATABASE_SOURCES}

  # Validation
  src/daemon/block_acceptor.cpp
  src/daemon/assumeutxo_precheck.cpp
  src/daemon/block_write_metrics.cpp
  src/daemon/block_relay_manager.cpp  # Phase G.2: Block propagation
  src/daemon/block_relay_source.cpp   # Selected chainstate adapter for exact wire serving
  src/daemon/block_relay_ingress.cpp  # Canonical typed relay adapter
  src/daemon/orchard_network_block.cpp # Typed network routing and completion
  src/daemon/tx_relay_manager.cpp  # Phase G.3: Mempool relay


  # Privacy
  ${DINERO_CORE_PRIVACY_SOURCES}

  # Genesis initialization (subsidy now in dinero_consensus library)
  src/daemon/genesis_init.cpp

  # Transaction pool
  src/daemon/transaction_pool.cpp

  # CLI version info
  src/cli/version.cpp

  # IPC oracle clients (Phase 9.2: Lightning event forwarding)
  ${DINERO_CORE_IPC_ORACLE_SOURCES}

)

target_include_directories(dinero_core BEFORE PUBLIC
  ${CMAKE_SOURCE_DIR}/third_party/rocksdb/include  # Must come BEFORE system paths to override Homebrew headers
)
target_include_directories(dinero_core PUBLIC
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/src
)

# Quality hardening: enable compiler warnings for core library
if(NOT MSVC)
  target_compile_options(dinero_core PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-mismatched-tags)
else()
  target_compile_options(dinero_core PRIVATE /W3)
  # chainstate_service.cpp instantiates the header-only Orchard replay types
  # and exceeds the default COFF section limit (fatal error C1128).
  target_compile_options(dinero_core PRIVATE /bigobj)
endif()

# RuntimeBlockBody and the unavailable capture entry share protocol value types.
# Only these sources need their headers here; backend compilation is enabled by the
# actual Orchard library edge below, never by the presence of headers.
set_property(SOURCE src/daemon/runtime_block_reader.cpp src/daemon/orchard_compact_unavailable.cpp APPEND PROPERTY
  INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/rust/orchard_backend/include")

# The concrete pool chain-source binding lives in the core adapter. Generic
# pool accounting does not depend on core/daemon code; no reverse archive edge.

target_link_libraries(dinero_core PUBLIC
  dinero_logging
  dinero_address_encoding
  dinero_crypto
  dinero_chainstate
  dinero_consensus
  dinero_bridge           # BridgeNode::* (Utreexo proof gen) — used by chainstate_service.cpp
  dinero_pool             # PoolDB / PoolManager / PayoutCalculator — used by chainstate_service.cpp
  dinero_wallet
  dinero_pq_wallet_handlers  # v8.2.6: native v3 P2MR pool fill (chainstate_service.cpp)
  dinero_rpc_client      # Bitcoin Core RPC for swaps (thin client; see firewall note)
  dinero_lightning_keys  # Phase 3: Lightning key derivation for gRPC wallet service
  dinero_gpu_mining      # GPU mining backends (Metal/CUDA/OpenCL)
  dinero_portmap_deps    # Optional UPnP/NAT-PMP P2P port mapping
  jsoncpp_static
  sqlite3
  secp256k1
  RocksDB::rocksdb
)

if(DINERO_ENABLE_QUIC AND TARGET dinero_ngtcp2)
  target_link_libraries(dinero_core PUBLIC dinero_ngtcp2)
  if(TARGET dinero_ngtcp2_crypto_ossl)
    target_link_libraries(dinero_core PUBLIC dinero_ngtcp2_crypto_ossl)
  elseif(TARGET dinero_ngtcp2_crypto_quictls)
    target_link_libraries(dinero_core PUBLIC dinero_ngtcp2_crypto_quictls)
  endif()
  if(WIN32)
    target_link_libraries(dinero_core PUBLIC ws2_32)
  endif()
endif()

# macOS Security framework is required because secure_random.cpp calls
# SecRandomCopyBytes (Apple's CSPRNG). Declared PUBLIC so test executables
# and other downstream targets that link dinero_core inherit the framework
# automatically — no per-target inline "-framework Security" needed.
# Mirrors the pattern at cmake/StaticSecp256k1.cmake:46 and the
# dinero_crypto INTERFACE declaration above. Linux/Windows ignore this.
if(APPLE)
  target_link_libraries(dinero_core PUBLIC "-framework Security")
endif()

# ═════════════════════════════════════════════════════════════════════
# Phase 3: Lightning Build-Time Decoupling COMPLETE
# ═════════════════════════════════════════════════════════════════════
# Lightning is now EXTERNAL - runs as standalone lightningd process
# - dinerod = pure L1 node (NO Lightning library linked)
# - lightningd = optional L2 daemon (links dinero_lightning)
# - Communication via gRPC (WalletClient → dinerod gRPC server)
#
# dinerod always uses stubs (Lightning service not embedded)
# ═════════════════════════════════════════════════════════════════════
target_sources(dinero_core PRIVATE src/daemon/lightning_stubs.cpp)
message(STATUS "⚡ Lightning: EXTERNAL (use standalone 'lightningd' binary)")
message(STATUS "   dinerod = pure L1 node (blockchain, mempool, wallet, gRPC)")
message(STATUS "   lightningd = optional L2 daemon (channels, HTLCs, routing)")

# Add compile definitions needed by core logic
target_compile_definitions(dinero_core PRIVATE
  CMAKE_SOURCE_DIR="${DINERO_RUNTIME_SOURCE_DIR}"  # SQL-first schema path
  # Version metadata: without these, the user-agent string baked into
  # p2p_manager.cpp's USER_AGENT (and a handful of other defaults in
  # http_rpc_server.cpp and ws/*) hits the "unknown" fallback because the
  # define on the dinerod executable target doesn't reach already-compiled
  # static-lib TUs. Same shape as dinero_rpc_handlers + dinerod.
  DINERO_CLI_GIT_SHA=${GIT_HASH}
  DINERO_GIT_COMMIT_FULL="${GIT_HASH_FULL}"
)

# ─────────────────────────────────────────────────────────────────────────
# Layer 4: Daemon Executable (Thin shell around libdinero_core)
# ─────────────────────────────────────────────────────────────────────────
add_subdirectory(src/daemon)

# Platform-specific linking with proper crypto libraries
# NOTE: OpenSSL is already configured earlier (lines 110-152)
# Don't call find_package again as it overrides vendored imported targets
if(NOT TARGET OpenSSL::Crypto)
  # This should never happen - OpenSSL targets are created above
  message(FATAL_ERROR "OpenSSL::Crypto target not found - check OpenSSL configuration above")
endif()

# Wallet encryption uses PBKDF2-HMAC-SHA512 (built into OpenSSL, no external dependencies)

# ═══════════════════════════════════════════════════════════════════════════
# jsoncpp is now BUNDLED in third_party/jsoncpp (no external dependency needed)
# ═══════════════════════════════════════════════════════════════════════════
# All targets use jsoncpp_static (Mac + Linux, no Homebrew or pkg-config needed)
# Legacy find_package code commented out:
#
# find_package(PkgConfig QUIET)
# if(PKG_CONFIG_FOUND)
#     pkg_check_modules(JSONCPP jsoncpp)
# endif()
# if(NOT JSONCPP_FOUND)
#     find_path(JSONCPP_INCLUDE_DIR json/json.h)
#     find_library(JSONCPP_LIBRARY jsoncpp)
# endif()
# Standalone Lightning daemon target wiring lives with src/lightningd/.
include(src/lightningd/CMakeLists.txt)

# Native MSVC needs CMake/vcpkg's imported libcurl target. Keep the existing
# raw `curl` link name for Unix-style builds that already resolve -lcurl.
if(WIN32)
  if(NOT TARGET CURL::libcurl)
    find_package(CURL REQUIRED)
  endif()
  set(DINERO_CURL_TARGET CURL::libcurl)
else()
  set(DINERO_CURL_TARGET curl)
endif()

# Standalone developer/miner tool target wiring lives with tools/.
include(tools/CMakeLists.txt)

# Product CLI target wiring lives with src/cli/.
include(src/cli/CMakeLists.txt)

# Embed VS_VERSION_INFO into each daemon binary so Explorer Properties
# -> Details shows the right version/company/component rather than an
# empty dialog. No-op outside Windows. See dinero_attach_win32_versioninfo()
# definition near the top of this file.
dinero_attach_win32_versioninfo(dinerod               "Dinero full node daemon")

# Reference wallet CLI and offline test wiring lives with src/wallet/reference/.
include(src/wallet/reference/CMakeLists.txt)

# External sibling project discovery stays in cmake/.
include(cmake/ExternalProjects.cmake)

# The swap watchtower program (macOS/Linux) and its install rule.
include(cmake/SwapTower.cmake)

# Install and package-gate policy lives in cmake/.
include(cmake/InstallRules.cmake)

# Test target registration lives in tests/CMakeLists.txt.
# Keep this as include() rather than add_subdirectory(): the legacy test
# definitions use root-relative source paths and root-scope CTest properties.
include(${CMAKE_SOURCE_DIR}/tests/CMakeLists.txt)

# Optional in-tree component switches live in cmake/.
include(cmake/OptionalComponents.cmake)

# Staged Orchard backend: independently build/test the real cryptographic
# library while transaction, wallet and chainstate integration is unfinished.
# Enabling this builds the component; it does not activate a transaction type.
option(DINERO_BUILD_ORCHARD_BACKEND "Build the staged Orchard backend" OFF)
if(DINERO_BUILD_ORCHARD_BACKEND)
  add_subdirectory(rust/orchard_backend)
endif()

# Wallet/consensus separation gate probes (K1/W1 forced-link executables and
# their ctests, label "separation"). Off by default; targets are EXCLUDE_FROM_ALL.
option(DINERO_SEPARATION_GATES "Build wallet/consensus separation gate probes" OFF)
if(DINERO_SEPARATION_GATES)
  add_subdirectory(tests/separation)
endif()

option(DINERO_MEMPOOL_SEPARATION_GATES "Build standalone mempool boundary probes" OFF)
if(DINERO_MEMPOOL_SEPARATION_GATES)
  add_subdirectory(tests/mempool_separation)
endif()

include(cmake/MempoolConsumers.cmake)


if(BUILD_TESTING AND DINERO_SHIELDED_POOL)
  add_test(NAME DineroPinnedSources COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/rust/shielded_fork/tests/check_record.py")
  set_tests_properties(DineroPinnedSources PROPERTIES TIMEOUT 120 LABELS "orchard")
endif()
if(BUILD_TESTING AND DINERO_SHIELDED_REGTEST_FORK AND TARGET dinerod AND TARGET migrate_shielded_datadir)
  add_executable(dinero_migration_block_fixture
    rust/shielded_fork/audit/migration_block_fixture.cpp)
  target_link_libraries(dinero_migration_block_fixture PRIVATE dinero_orchard_snapshot dinero_orchard_block_context)
  if(TARGET qt_private_migration_regtest)
    set(DINERO_PRIVATE_MIGRATION_TEST_ARGS --qt-widget $<TARGET_FILE:qt_private_migration_regtest>)
  endif()
  add_test(NAME DineroPrivateMigration COMMAND python3 -B
    "${CMAKE_SOURCE_DIR}/tests/integration/test_dinero_private_migration.py"
    $<TARGET_FILE:dinerod> $<TARGET_FILE:migrate_shielded_datadir> ${DINERO_PRIVATE_MIGRATION_TEST_ARGS})
  set_tests_properties(DineroPrivateMigration PROPERTIES TIMEOUT 1200 RUN_SERIAL TRUE
    LABELS "integration;e2e-daemon;wallet;orchard;reorg" ENVIRONMENT "RAYON_NUM_THREADS=2")
  foreach(case funding pending)
    add_test(NAME DineroPrivateFunding_${case} COMMAND python3 -B
      "${CMAKE_SOURCE_DIR}/tests/integration/test_dinero_private_funding.py"
      $<TARGET_FILE:dinerod> $<TARGET_FILE:migrate_shielded_datadir> --case ${case})
    set_tests_properties(DineroPrivateFunding_${case} PROPERTIES TIMEOUT 1200 RUN_SERIAL TRUE
      LABELS "integration;e2e-daemon;wallet;orchard;reorg" ENVIRONMENT "RAYON_NUM_THREADS=2")
  endforeach()
  foreach(case wallet floor lost undone)
    add_test(NAME DineroPrivateWallet_${case} COMMAND python3 -B
      "${CMAKE_SOURCE_DIR}/tests/integration/test_dinero_private_wallet.py"
      $<TARGET_FILE:dinerod> $<TARGET_FILE:migrate_shielded_datadir> --case ${case})
    set_tests_properties(DineroPrivateWallet_${case} PROPERTIES TIMEOUT 1200 RUN_SERIAL TRUE
      LABELS "integration;e2e-daemon;wallet;orchard;reorg" ENVIRONMENT "RAYON_NUM_THREADS=2")
  endforeach()
  # A sent payment stays sent: after a crash, next to a refused one, and for later peers.
  foreach(case crash mined offer)
    add_test(NAME DineroWaitingPayments_${case} COMMAND python3 -B
      "${CMAKE_SOURCE_DIR}/tests/integration/test_dinero_waiting_payments.py"
      $<TARGET_FILE:dinerod> $<TARGET_FILE:migrate_shielded_datadir> --case ${case})
    set_tests_properties(DineroWaitingPayments_${case} PROPERTIES TIMEOUT 1200 RUN_SERIAL TRUE
      LABELS "integration;e2e-daemon;wallet;orchard;reorg" ENVIRONMENT "RAYON_NUM_THREADS=2")
  endforeach()
  # A node that is updated after the switch. The old side is this build with the old rules.
  foreach(case before refused branch pending snapshot light long deep settled ahead reindex)
    add_test(NAME DineroLateUpdate_${case} COMMAND python3 -B
      "${CMAKE_SOURCE_DIR}/tests/integration/test_dinero_late_update.py"
      $<TARGET_FILE:dinerod> $<TARGET_FILE:migrate_shielded_datadir> --case ${case})
    set_tests_properties(DineroLateUpdate_${case} PROPERTIES TIMEOUT 1200 RUN_SERIAL TRUE
      LABELS "integration;e2e-daemon;wallet;orchard;reorg" ENVIRONMENT "RAYON_NUM_THREADS=2")
  endforeach()
  set_tests_properties(DineroLateUpdate_long PROPERTIES TIMEOUT 3600)  # 2,100 blocks.
  set_tests_properties(DineroLateUpdate_deep DineroLateUpdate_settled PROPERTIES TIMEOUT 3600)  # A long branch is undone.
  # Two connected nodes change to a longer chain that a third one built apart from them.
  add_test(NAME DineroNetworkSplit COMMAND python3 -B
    "${CMAKE_SOURCE_DIR}/tests/integration/test_dinero_network_split.py"
    $<TARGET_FILE:dinerod> $<TARGET_FILE:migrate_shielded_datadir>)
  set_tests_properties(DineroNetworkSplit PROPERTIES TIMEOUT 1200 RUN_SERIAL TRUE
    LABELS "integration;e2e-daemon;wallet;orchard;reorg" ENVIRONMENT "RAYON_NUM_THREADS=2")
  # A longer branch reaches a node behind the one that changes to it, without a new block.
  add_test(NAME DineroBranchChange COMMAND python3 -B
    "${CMAKE_SOURCE_DIR}/tests/integration/test_dinero_branch_change.py"
    $<TARGET_FILE:dinerod> $<TARGET_FILE:migrate_shielded_datadir>)
  set_tests_properties(DineroBranchChange PROPERTIES TIMEOUT 1200 RUN_SERIAL TRUE
    LABELS "integration;e2e-daemon;p2p;reorg" ENVIRONMENT "RAYON_NUM_THREADS=2")
  # Two blocks of the same moment, one with a payment: the node that took the other one changes over at once.
  add_test(NAME DineroOneBlockRace COMMAND python3 -B
    "${CMAKE_SOURCE_DIR}/tests/integration/test_dinero_one_block_race.py"
    $<TARGET_FILE:dinerod> $<TARGET_FILE:migrate_shielded_datadir>)
  set_tests_properties(DineroOneBlockRace PROPERTIES TIMEOUT 1200 RUN_SERIAL TRUE
    LABELS "integration;e2e-daemon;wallet;p2p;reorg" ENVIRONMENT "RAYON_NUM_THREADS=2")
  # The only neighbour sends a block in its short form, then the block below it.
  add_test(NAME DineroChildBeforeParent COMMAND python3 -B
    "${CMAKE_SOURCE_DIR}/tests/integration/test_dinero_child_before_parent.py"
    $<TARGET_FILE:dinerod> $<TARGET_FILE:migrate_shielded_datadir>)
  set_tests_properties(DineroChildBeforeParent PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE
    LABELS "integration;e2e-daemon;p2p" ENVIRONMENT "RAYON_NUM_THREADS=2")
  # What a dishonest or outdated peer could try. Name, script and extra arguments.
  set(saved_pair "${CMAKE_SOURCE_DIR}/rust/shielded_fork/audit/evidence/one-extra-una")
  foreach(row IN ITEMS
      "MigrationConservation|migration_conservation"
      "StaleMigrationMempool|stale_migration_mempool"
      "ForkPendingOrchard|fork_pending_orchard"
      "UnupgradedMiner|unupgraded_miner"
      "FirstBoundaryRace|first_boundary_race|${CMAKE_BINARY_DIR}/first-boundary-race"
      "MinerOverclaim|miner_overclaim|$<TARGET_FILE:dinero_migration_block_fixture>|${saved_pair}"
      "SnapshotBlockAdmission|snapshot_block_admission|$<TARGET_FILE:dinero_migration_block_fixture>|${saved_pair}"
      "OneExtraUnaBlock|one_extra_una_block|$<TARGET_FILE:dinero_migration_block_fixture>|${saved_pair}|--check-evidence|${saved_pair}/block")
    string(REPLACE "|" ";" row "${row}")
    list(POP_FRONT row name script)
    add_test(NAME Dinero${name} COMMAND python3 -B
      "${CMAKE_SOURCE_DIR}/tests/integration/test_dinero_${script}.py"
      $<TARGET_FILE:dinerod> $<TARGET_FILE:migrate_shielded_datadir> ${row})
    set_tests_properties(Dinero${name} PROPERTIES TIMEOUT 1200 RUN_SERIAL TRUE
      LABELS "integration;e2e-daemon;wallet;orchard;reorg" ENVIRONMENT "RAYON_NUM_THREADS=2")
  endforeach()
  # A wallet keeps its coins when its node downloads the chain anew.
  foreach(case download copy public)
    add_test(NAME DineroNewChainData_${case} COMMAND python3 -B
      "${CMAKE_SOURCE_DIR}/tests/integration/test_dinero_new_chain_data.py"
      $<TARGET_FILE:dinerod> $<TARGET_FILE:migrate_shielded_datadir> --case ${case})
    set_tests_properties(DineroNewChainData_${case} PROPERTIES TIMEOUT 2400 RUN_SERIAL TRUE
      LABELS "integration;e2e-daemon;wallet;orchard;reorg" ENVIRONMENT "RAYON_NUM_THREADS=2")
  endforeach()
  # An older copy of the wallet or of the chain data catches up; a rescan changes nothing.
  foreach(case file only plain chain gone rescan)
    add_test(NAME DineroOlderCopy_${case} COMMAND python3 -B
      "${CMAKE_SOURCE_DIR}/tests/integration/test_dinero_older_copy.py"
      $<TARGET_FILE:dinerod> $<TARGET_FILE:migrate_shielded_datadir> --case ${case})
    set_tests_properties(DineroOlderCopy_${case} PROPERTIES TIMEOUT 1200 RUN_SERIAL TRUE
      LABELS "integration;e2e-daemon;wallet;orchard;reorg" ENVIRONMENT "RAYON_NUM_THREADS=2")
  endforeach()
  if(TARGET test_orchard_wallet_cycle_daemon)
    foreach(case file-v3 before-v3 plain-v3 chain-v3 gone-v3)
      add_test(NAME DineroOlderCopy_${case} COMMAND python3 -B
        "${CMAKE_SOURCE_DIR}/tests/integration/test_dinero_older_copy.py"
        $<TARGET_FILE:dinerod> $<TARGET_FILE:migrate_shielded_datadir>
        $<TARGET_FILE:test_orchard_wallet_cycle_daemon> --case ${case})
      set_tests_properties(DineroOlderCopy_${case} PROPERTIES TIMEOUT 1200 RUN_SERIAL TRUE
        LABELS "integration;e2e-daemon;wallet;orchard;reorg" ENVIRONMENT "RAYON_NUM_THREADS=2")
    endforeach()
  endif()
  # A wallet restored from its words still finds and updates its old private coins.
  if(TARGET test_orchard_wallet_cycle_daemon)
    foreach(case full before after)
      add_test(NAME DineroRestoredWallet_${case} COMMAND python3 -B
        "${CMAKE_SOURCE_DIR}/tests/integration/test_dinero_restored_wallet.py"
        $<TARGET_FILE:dinerod> $<TARGET_FILE:migrate_shielded_datadir>
        $<TARGET_FILE:test_orchard_wallet_cycle_daemon> --case ${case})
      set_tests_properties(DineroRestoredWallet_${case} PROPERTIES TIMEOUT 1200 RUN_SERIAL TRUE
        LABELS "integration;e2e-daemon;wallet;orchard;reorg" ENVIRONMENT "RAYON_NUM_THREADS=2")
    endforeach()
    # A payment that can never be mined gives back the other coins it holds.
    foreach(case payment restored deposit rewards received received-private received-deposit received-deposit-mined)
      add_test(NAME DineroTwoDevices_${case} COMMAND python3 -B
        "${CMAKE_SOURCE_DIR}/tests/integration/test_dinero_two_devices.py"
        $<TARGET_FILE:dinerod> $<TARGET_FILE:migrate_shielded_datadir>
        $<TARGET_FILE:test_orchard_wallet_cycle_daemon> --case ${case})
      set_tests_properties(DineroTwoDevices_${case} PROPERTIES TIMEOUT 1200 RUN_SERIAL TRUE
        LABELS "integration;e2e-daemon;wallet;orchard;reorg" ENVIRONMENT "RAYON_NUM_THREADS=2")
    endforeach()
    # A payment never takes more coins than one transaction can.
    add_test(NAME DineroManyCoins COMMAND python3 -B
      "${CMAKE_SOURCE_DIR}/tests/integration/test_dinero_many_coins.py"
      $<TARGET_FILE:dinerod> $<TARGET_FILE:migrate_shielded_datadir>
      $<TARGET_FILE:test_orchard_wallet_cycle_daemon>)
    set_tests_properties(DineroManyCoins PROPERTIES TIMEOUT 1200 RUN_SERIAL TRUE
      LABELS "integration;e2e-daemon;wallet;orchard" ENVIRONMENT "RAYON_NUM_THREADS=2")
  endif()
endif()
