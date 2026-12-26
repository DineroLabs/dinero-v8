# Dinero-owned Rust sources for Option A

The release source contains `rust/owned_sources/dinero-shielded-stack.tar`.
Its SHA-256 is pinned in `scripts/ci/shielded_stack/stack.json`. The bundle
contains a complete versioned Cargo registry and the qualified Orchard and
Halo 2 source corrections. Pasta, RedDSA, note encryption and the other Rust
dependencies are in the same registry archive. It is a copy under Dinero's
control; no crate is fetched from Zcash infrastructure during a build.

`rust/owned_sources/materialize.py` checks the bundle, every archived file,
the two patches and the backend lock. It writes the verified sources into an
ignored directory. CMake runs it before building. The `rust/.cargo` and
`third_party/bulletproofs_ffi/.cargo` configurations require offline Cargo and
replace the registry with that directory. Both shipping manifests select the
owned Orchard source, and the backend also selects the owned Halo 2 source.
Cargo fails if the archive or either replacement source is absent. The
shipping locks match the qualified owned graph.

To check a source checkout:

```sh
python3 scripts/ci/check_owned_rust_sources.py
python3 scripts/ci/make_rust_source_archive.py make out/
python3 scripts/ci/make_rust_source_archive.py verify out/dinero-rust-sources.tar.gz
```

The first command uses a fresh Cargo home and checks the resolved source path
of every package in all three Rust projects. The final command builds all
three with no network and no cached crates. The release archive workflow
attaches the exact registry archive and its SHA-256 to eligible stable tags;
the release source itself holds the two patches and their pinned outer bundle.

Changing the bundle, either patch, the locks or the selected compiler needs a
new qualification result and release review. The owned source corrections do
not change Orchard proof arithmetic or the chain rules.

The Dinero shielded pool (Option B) is built from the registry archive inside
the same bundle. `rust/shielded_fork/prepare.py` derives its sources at build
time, and `rust/shielded_fork/modifications.json` pins every change. See
[its README](../rust/shielded_fork/README.md).
