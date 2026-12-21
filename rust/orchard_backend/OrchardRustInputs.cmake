# Track nested wallet modules and every checked-in vendored dependency input.
# CONFIGURE_DEPENDS notices additions/removals; the manifest also invalidates
# the archive when a removed input no longer appears in the dependency list.
file(GLOB_RECURSE ORCHARD_RUST_INPUT_FILES CONFIGURE_DEPENDS LIST_DIRECTORIES false
  "${CMAKE_CURRENT_LIST_DIR}/src/*.rs"
  "${CMAKE_CURRENT_LIST_DIR}/vendor/*")
list(SORT ORCHARD_RUST_INPUT_FILES)
string(REPLACE ";" "\n" ORCHARD_RUST_INPUT_CONTENT "${ORCHARD_RUST_INPUT_FILES}")
set(ORCHARD_RUST_INPUT_MANIFEST "${CMAKE_CURRENT_BINARY_DIR}/orchard-rust-inputs.txt")
file(CONFIGURE OUTPUT "${ORCHARD_RUST_INPUT_MANIFEST}"
  CONTENT "${ORCHARD_RUST_INPUT_CONTENT}\n" @ONLY)
set(ORCHARD_RUST_INPUTS ${ORCHARD_RUST_INPUT_FILES}
  "${ORCHARD_RUST_INPUT_MANIFEST}" "${CMAKE_CURRENT_LIST_FILE}")
# The owned crates live outside this crate's vendor directory. A change to
# how they are unpacked must also invalidate an existing release archive.
if(NOT "$ENV{DINERO_SHIELDED_QUALIFICATION}" STREQUAL "1"
   AND EXISTS "${CMAKE_CURRENT_LIST_DIR}/../owned_sources/dinero-shielded-stack.tar")
  set(_owned_rust_root "${CMAKE_CURRENT_LIST_DIR}/../owned_sources")
  set(_owned_rust_inputs
    "${_owned_rust_root}/dinero-shielded-stack.tar"
    "${_owned_rust_root}/materialize.py"
    "${_owned_rust_root}/../../scripts/ci/shielded_stack/owned_patches.py"
    "${_owned_rust_root}/../../scripts/ci/shielded_stack/stack.json"
    "${_owned_rust_root}/materialized/overrides/orchard/src/pczt/prover.rs"
    "${_owned_rust_root}/materialized/overrides/halo2_proofs/src/plonk/error.rs")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_owned_rust_inputs})
  list(APPEND ORCHARD_RUST_INPUTS ${_owned_rust_inputs})
endif()
