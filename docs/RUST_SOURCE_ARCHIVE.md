# Our own copy of the Rust dependencies

Dinero's private payments use the Orchard library and about 190 Rust packages
under it. The build downloads them from crates.io. They are pinned by checksum
in the lock files, so nobody can change them under us — but a new machine can
only download them while crates.io keeps serving them.

So that Dinero never depends on that, every build of `dinero-main` and every
release tag produces **one archive holding the exact source of every Rust
dependency**, and proves the archive is enough: CI builds all three Rust
projects from it with the network switched off and an empty package cache.

We do not keep these sources inside the repository. A copy in the tree can be
edited quietly; an archive of the published packages cannot, because Cargo
checks every file against the checksums published with each package.

## What is in it

`dinero-rust-sources.tar.gz` contains:

- `vendor/` — every package, exactly as published on crates.io
- `cargo-config.toml` — tells Cargo to use `vendor/` instead of the network
- `locks/` — the lock files the archive was made for
- `FILES.sha256` — a checksum for every file

Next to it: `dinero-rust-sources.tar.gz.sha256`, the commit it was made from,
and the compiler version.

The archive is reproducible. The same lock files give the same bytes, so
anyone can make it again and compare the checksum.

## Make it

    python3 scripts/ci/make_rust_source_archive.py make out/

## Check that it is enough to build

    python3 scripts/ci/make_rust_source_archive.py verify out/dinero-rust-sources.tar.gz

This unpacks the archive to a temporary directory and builds every Rust
project from it, offline, with an empty Cargo home. It fails if a package is
missing, if any file was changed, or if the archive was made for different
lock files.

## Build Dinero from it when crates.io is not available

    tar xzf dinero-rust-sources.tar.gz
    mkdir -p .cargo
    sed "s|directory = \"vendor\"|directory = \"$PWD/dinero-rust-sources/vendor\"|" \
        dinero-rust-sources/cargo-config.toml > .cargo/config.toml

Run those from the top of the Dinero source tree, then build as usual. The Rust
compiler itself is separate; keep its installer for the pinned version in
`rust/orchard_backend/rust-toolchain.toml` alongside the archive.

## What to keep, per release

Keep the archive, its `.sha256`, and the Rust installer for the pinned version
on storage we control, next to the release binaries. CI keeps its copy for 90
days only.
