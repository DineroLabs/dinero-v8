# Pinned Option A source bundle

`dinero-shielded-stack.tar` is the deterministic archive produced from
`DineroLabs/orchard` by `dinero-qualification/pack.py`. It is pinned by
`scripts/ci/shielded_stack/stack.json` at SHA-256
`0cdb859855c3aed9964bd27412575ba106444f5064fb9cf70f0fbdb5fffc1e19`.

The archive includes the versioned registry for the release Rust graph, the
Orchard and Halo 2 source patches, and the qualified backend Cargo.lock.
`materialize.py` verifies and expands it. The generated directory is ignored;
do not edit it. Run `python3 scripts/ci/check_owned_rust_sources.py` from the
repository root to prove the production manifests, locks and resolved package
paths use this bundle offline.

Option B's protocol changes are not in this bundle.
