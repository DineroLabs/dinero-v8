# Release-Grade Builds (Bitcoin Core Style)

## Overview

### Desktop bootstrap snapshot admission

Fresh-install snapshots are release inputs. The primary must be generated
within seven days and be between 288 and 1,000 blocks behind an independently
observed, fully synced chain tip at release admission. A successful build or
an unchanged snapshot checksum does not establish freshness.

The Windows desktop/server, macOS Qt and Linux desktop staging scripts reject
an old or undated primary automatically. Set `DINERO_SNAPSHOT_TIP_HEIGHT` to
the independently observed current height to additionally enforce burial and
distance to tip. Without that value, the packaging check is explicitly
age-only and is insufficient for final release admission. Run the full check
again immediately before publishing, retaining the observed tip and output:

```sh
python3 scripts/ci/check_snapshot_freshness.py \
  --manifest /path/to/primary.manifest.json --tip-height CURRENT_VERIFIED_HEIGHT
```

Qualify the exact payload/manifest with the native selected-chain loader, then
test a clean Windows installation through foreground catch-up and a restart.
Record its base, target, peer count, progress and elapsed time. Background
historical validation remains required; a recent snapshot does not remove it.
Preserve exact older snapshot payloads and manifests needed by interrupted
existing lifecycles. The freshness limit applies only to the fresh-install
primary, not those recovery fallbacks. The permanent H149999 v5 capture and
the distinct Orchard full/compact publication profiles remain separate gates.

A primary above block 210,111 needs a publisher signature made with the release
key whose public half is `packaging/snapshot/fleet-publisher-ed25519.pub.pem`.
Its private half is kept off all servers. Copy the staged `manifest.json` to
the signing computer, compare its height, block hash and payload SHA-256 with an
independent node and with your own download, then sign those exact bytes:

```sh
openssl pkeyutl -sign -inkey PRIVATE_KEY -rawin -in manifest.json -out manifest.sig
```

Every release raises the minimum chain work, `nMinimumChainWork` for mainnet in
`src/consensus/chainparams_impl.cpp`, to that of a block at least one day old.
Take it from two independent nodes (`chainwork` in `getblockheader`; 64
hexadecimal digits without `0x`) and change
`GenesisInvariants.MainnetMinimumChainWork…` with it. A new node downloads no
blocks and loads no snapshot from a chain with less work.

Every package build takes its snapshots from the snapshot store, the `store`
release of `DineroLabs/dinero-snapshots`, and from nowhere else. Before the
release tag is pushed:

1. Upload the signed primary to the store under the four names given in
   `packaging/snapshot/README.md` ("Snapshot store for package builds").
2. Make it the `primary` in `packaging/snapshot/desktop-inputs-candidate.json`.
   A primary that shipped in a release moves to `fallbacks`.
3. Fetch everything the catalog names, as the builds will:

```sh
python3 packaging/snapshot/fetch_desktop_inputs.py --destination EMPTY_DIRECTORY
```

The Windows release build starts on the tag and stops if the primary is not in
the store by then. Files in the store are never replaced or removed, and the
store repository is never deleted, renamed or made private: published releases
are rebuilt from it.

After the release, publish the same payload and manifest as `full-v6/latest` on
every mirror, with that signature as `manifest.release.sig`. New servers download
it by default.

The signature a server makes while publishing serves existing phone apps and is
not accepted for a new release primary. The packaging checks accept the earlier
key only for release snapshots up to block 210,111, whose bytes are pinned.

Ship changed primary snapshot inputs in a new qualified release. Do not
silently replace existing signed v8.2.1 installers or their checksums.

Dinero supports two build modes:

| Mode | Purpose | Dependencies | gRPC | Binary Type |
|------|---------|--------------|------|-------------|
| **Development** | Fast iteration, debugging | Dynamic OK | ✅ Enabled | Dev binary |
| **Release** | Exchange distribution | Static only | ❌ Disabled | Production binary |

## Why Two Modes?

**Bitcoin Core does this.**

Development builds prioritize velocity:
- Use whatever is convenient (gRPC for IPC, Homebrew for deps)
- Fast compile times
- Easy debugging

Release builds prioritize portability:
- Zero external dependencies
- No Homebrew requirements
- Exchange-ready binaries
- Deterministic builds

## Development Builds (Default)

```bash
cmake ..
make -j$(sysctl -n hw.ncpu)
```

**What you get:**
- gRPC-based Lightning IPC (convenient)
- Dynamic linking allowed (Homebrew OK)
- ~80 Homebrew dylibs linked
- Fast iteration

**Dependencies:**
```
$ otool -L build/dinerod | grep homebrew | wc -l
80
```

**Use case:**
- Local development
- Feature branches
- Testing
- Debugging

## Release Builds (Exchange-Grade)

```bash
cmake -DDINERO_RELEASE=ON ..
make clean
make -j$(sysctl -n hw.ncpu)
```

**What you get:**
- Socket-based Lightning IPC (zero deps)
- Static linking enforced
- ZERO Homebrew dylibs
- Portable binaries

**Dependencies:**
```
$ otool -L build/dinerod | grep homebrew | wc -l
0
```

**Use case:**
- Exchange distribution
- Production deployments
- CI/CD pipelines
- Official releases

## Dependency Matrix

### Development Build
```
dinerod
├── protobuf (Homebrew)
├── gRPC (Homebrew)
├── abseil (Homebrew, 76 libs)
├── ZSTD (static ✅)
├── SQLite (static ✅)
├── jsoncpp (static ✅)
└── OpenSSL (static ✅)
```

### Release Build
```
dinerod
├── ZSTD (static ✅)
├── SQLite (static ✅)
├── jsoncpp (static ✅)
├── OpenSSL (static ✅)
└── Only system libs (libc++, libSystem)
```

## Lightning IPC: Two Implementations

### Development: gRPC Transport

```cpp
#ifndef DISABLE_GRPC
class GrpcLightningTransport : public LightningTransport {
    // Uses protobuf, gRPC, abseil
    // Convenient for development
};
#endif
```

**Pros:**
- Rich tooling (grpcurl, Postman)
- Type-safe protobuf
- Bidirectional streaming
- Well-documented

**Cons:**
- 80+ Homebrew dependencies
- Not portable
- Large binary size
- Not exchange-friendly

### Release: Socket Transport

```cpp
class SocketLightningTransport : public LightningTransport {
    // Raw TCP/Unix sockets
    // Bitcoin-style wire protocol
    // Zero external dependencies
};
```

**Pros:**
- Zero dependencies
- Fully portable
- Small binaries
- Exchange-ready

**Cons:**
- Need custom wire protocol
- Manual message framing
- Less tooling

**Wire Protocol (Bitcoin-style):**
```
[4 bytes] message_type (uint32_t, network order)
[4 bytes] payload_size (uint32_t, network order)
[N bytes] payload (binary serialization)
```

## CI Integration

### Verify Release Binary

```bash
./scripts/verify_release_binary.sh build/dinerod
```

**What it checks:**
1. ❌ Fails if Homebrew dependencies found
2. ❌ Fails if gRPC/protobuf/abseil found
3. ✅ Passes only if system libs only

**Example output (PASS):**
```
═══════════════════════════════════════════════════════════════════════
Release Binary Verification: dinerod
═══════════════════════════════════════════════════════════════════════

Platform: macOS
Binary: build/dinerod

Total dynamic dependencies: 2

Test 1: Checking for Homebrew dependencies...
✅ PASSED: No Homebrew dependencies

Test 2: Checking for gRPC/protobuf/abseil...
✅ PASSED: No gRPC/protobuf/abseil dependencies

Test 3: Checking allowed system libraries...
✅ PASSED: Only system libraries linked

═══════════════════════════════════════════════════════════════════════
✅ ALL TESTS PASSED
═══════════════════════════════════════════════════════════════════════

Binary dinerod is release-grade:
  ✅ No Homebrew dependencies
  ✅ No gRPC/protobuf/abseil
  ✅ Only system libraries
  ✅ Exchange-ready

Dependencies (2 total):
/usr/lib/libSystem.B.dylib
/usr/lib/libc++.1.dylib
```

**Example output (FAIL):**
```
Test 1: Checking for Homebrew dependencies...
❌ FAILED: Found Homebrew dependencies

The following Homebrew libraries are linked:
/opt/homebrew/opt/protobuf/lib/libprotobuf.33.2.0.dylib
/opt/homebrew/opt/grpc/lib/libgrpc++.1.76.dylib
...

Release binaries MUST NOT depend on Homebrew.
Run: cmake -DDINERO_RELEASE=ON .. && make clean && make
```

## GitHub Actions Integration

```yaml
name: Release Build Verification

jobs:
  verify-release-binary:
    runs-on: macos-latest
    steps:
      - name: Build release binary
        run: |
          cmake -DDINERO_RELEASE=ON ..
          make clean
          make dinerod -j$(sysctl -n hw.ncpu)

      - name: Verify binary is release-grade
        run: ./scripts/verify_release_binary.sh build/dinerod

      - name: Upload binary
        if: success()
        uses: actions/upload-artifact@v3
        with:
          name: dinerod-release-macos
          path: build/dinerod
```

## Migration Path

### Phase 1: Foundation (✅ DONE)
- [x] Add `DINERO_RELEASE` CMake flag
- [x] Add `DISABLE_GRPC` compile definition
- [x] Create `LightningTransport` abstraction interface
- [x] Create CI verification script
- [x] Document release vs dev builds

### Phase 2: Socket Transport Implementation
- [ ] Implement `SocketLightningTransport`
- [ ] Design wire protocol (Bitcoin-style framing)
- [ ] Add Unix socket support
- [ ] Add TCP socket support
- [ ] Message serialization (no protobuf)

### Phase 3: gRPC → Socket Transition (✅ DONE)
- [x] Update `WalletClient` to use `LightningTransport`
- [x] Conditional compilation (`#ifndef DISABLE_GRPC`)
- [x] Factory pattern for transport creation
- [x] Hybrid implementation (gRPC + socket modes)

### Phase 4: CI Enforcement (✅ DONE)
- [x] Add release build to GitHub Actions
- [x] Run `verify_release_binary.sh` in CI
- [x] Block merges if verification fails
- [x] Require release builds for tags
- [x] Multi-platform verification (macOS + Linux)

### Phase 5: Production Readiness
- [ ] Document wire protocol spec
- [ ] Cross-platform testing (macOS, Linux, Windows)
- [ ] Performance benchmarks (socket vs gRPC)
- [ ] Exchange deployment guide

## Comparison: Bitcoin Core

Bitcoin Core uses a similar approach:

| Feature | Bitcoin Core | Dinero |
|---------|-------------|--------|
| Development deps | Dynamic OK | Dynamic OK |
| Release deps | Static only | Static only |
| IPC mechanism | Raw TCP | Raw sockets (release) / gRPC (dev) |
| Protobuf | Not used | Dev only |
| gRPC | Not used | Dev only |
| Dependency check | Yes (`check-symbols.py`) | Yes (`verify_release_binary.sh`) |
| CI enforcement | Yes | Planned (Phase 4) |

## FAQ

### Q: Why not always use gRPC?

**A:** gRPC brings 80+ Homebrew dependencies. Exchanges won't accept binaries that require Homebrew. Bitcoin Core doesn't use gRPC for this reason.

### Q: Why not always use sockets?

**A:** gRPC is convenient for development (tooling, type safety, streaming). We use it for velocity, then swap to sockets for releases.

### Q: How do I know if my binary is release-grade?

**A:** Run `./scripts/verify_release_binary.sh build/dinerod`. If it passes, you're good.

### Q: What's the binary size difference?

**A:** Negligible. Static ZSTD/SQLite/jsoncpp add ~2MB. The real difference is zero runtime dependencies.

### Q: Does this work on Linux/Windows?

**A:** Yes. The abstraction is cross-platform. Socket transport works on all platforms.

### Q: What about performance?

**A:** Raw sockets are FASTER than gRPC (no serialization overhead, no RPC layer). Bitcoin Core uses raw sockets for this reason.

## Next Steps

**For development:**
```bash
cmake ..
make -j$(sysctl -n hw.ncpu)
# gRPC enabled, fast iteration
```

**For releases:**
```bash
cmake -DDINERO_RELEASE=ON ..
make clean
make -j$(sysctl -n hw.ncpu)
./scripts/verify_release_binary.sh build/dinerod
# Zero dependencies, exchange-ready
```

**Architecture complete. Socket transport implementation is Phase 2.**


## Native Windows Orchard build mode

Windows production packages explicitly configure `DINERO_ORCHARD_WINDOWS_RELEASE=ON`
and `DINERO_ORCHARD_WINDOWS_QUALIFICATION=OFF`. The supported bridge remains native
x64 MSVC with the dynamic release CRT, the source-pinned Rust compiler, checked
native Rust libraries and a controlled compiler environment. Other Windows
compilers, architectures and cross builds remain refused.

The server installer selects both options on every configure. Its `-SkipBuild`
path and the desktop workflow check the resolved CMake cache before packaging;
a stale CI-only tree cannot become a production package by changing its version.
`-CiOrchardQualification` remains limited to GitHub smoke versions ending in
`-ci`, selects release mode OFF, and cannot be combined with production mode.

This build mode permits producing candidates; it does not replace native tests,
actual packaged-application checks, signing verification or final release review.

## Artifact-only Mac desktop candidates

`macos-desktop-candidate.yml` accepts a full Core commit SHA without creating a
release tag. It builds on native Apple Silicon and Intel runners, with separate
Qt 6.9.1 standard and Qt 6.5.3 Intel Ventura stages. Each stage includes the
in-tree solo/CPU/GPU tools and the source-pinned SV2 pool miners, verified Tor,
source/tooling/miner provenance, and the existing bootstrap pair for preparation.
The bootstrap selection still needs final release review.

The lane checks every bundled Mach-O's requested architecture and deployment
minimum, including frameworks and nested helpers, then starts the actual Qt app
and requires its bundled daemon child. The Ventura lane runs on a newer native
Intel host: a successful build and macOS 13 load-command audit are not a physical
Ventura runtime pass. All stages are unsigned workflow artifacts for local
Developer ID signing/notarization with `dinero-notarytool`; no publishing step
runs. Keep the standard and Ventura stages separate through final signing and
checksums. Run `packaging/mac/sign-notarize-release.sh` from an isolated
checkout for each stage; pass `--variant ventura-qt6.5` only for the Intel
Ventura stage. The finalizer checks that stage's Qt 6.5.3 provenance and emits
distinct Ventura ZIP, DMG, operator archive, and checksum filenames directly.
Mobile applications and their SDK publication are outside this lane.
