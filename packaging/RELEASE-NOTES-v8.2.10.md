# Dinero v8.2.10 candidate

Core, Qt and the NodeCore SDK now build their Rust dependencies from a
checksum-pinned Dinero archive. It includes Orchard, Halo 2, Pasta and RedDSA.
Cargo builds offline. No new activation height, address format or migration
is required. Existing wallets use the same keys and notes.

For source builds, use the complete checkout including
`rust/owned_sources/dinero-shielded-stack.tar`. Verify it with
`python3 scripts/ci/check_owned_rust_sources.py`. The release inventory
includes the archive and its SHA-256 alongside the registry sources.

Before upgrading, keep your recovery phrase and wallet backup secure. Shut
down the old app before opening its wallet with the new version.
