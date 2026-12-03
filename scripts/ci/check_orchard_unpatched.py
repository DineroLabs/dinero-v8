#!/usr/bin/env python3
"""Prove that Dinero builds the unmodified Orchard crate from crates.io.

Until v8.2.8 a patched local copy was built instead. This check fails if any
of the ways back to a local or altered copy reappears:

  * the backend's Cargo.toml redirects a crate ([patch] or [replace]), or
    names orchard by path or git;
  * a vendored copy of the crate is in the tree;
  * Cargo.lock does not name orchard exactly once, from the crates.io
    registry, at the pinned version and the pinned checksum.

The checksum is the SHA-256 of the published .crate file. To upgrade Orchard,
change the pins here in the same change as Cargo.toml and Cargo.lock, so that a
reviewer sees all three.
"""
import pathlib
import sys
import tomllib

ROOT = pathlib.Path(__file__).resolve().parents[2]
BACKEND = ROOT / "rust" / "orchard_backend"
PINNED_VERSION = "0.16.0"
PINNED_CHECKSUM = "4ae7ceb7b5387bd76cf3c0712f57708795c925cecf097036cedb60b5c3706e8f"
REGISTRY = "registry+https://github.com/rust-lang/crates.io-index"


def problems(backend: pathlib.Path) -> list[str]:
    found = []
    manifest = tomllib.loads((backend / "Cargo.toml").read_text())
    for table in ("patch", "replace"):
        if manifest.get(table):
            found.append(f"Cargo.toml has a [{table}] section; no crate may be redirected")
    for section in ("dependencies", "dev-dependencies", "build-dependencies"):
        spec = manifest.get(section, {}).get("orchard")
        if spec is None:
            continue
        if isinstance(spec, str):
            spec = {"version": spec}
        for key in ("path", "git", "registry", "package"):
            if key in spec:
                found.append(f"Cargo.toml [{section}] orchard uses '{key}'; it must come from crates.io by version")
        if section == "dependencies" and spec.get("version") != "=" + PINNED_VERSION:
            found.append(f"Cargo.toml pins orchard to {spec.get('version')!r}, expected '={PINNED_VERSION}'")
    if "orchard" not in manifest.get("dependencies", {}):
        found.append("Cargo.toml does not depend on orchard")
    vendor = backend / "vendor"
    if vendor.exists() and any(vendor.iterdir()):
        found.append("rust/orchard_backend/vendor is not empty; no vendored copy may be in the tree")
    lock = tomllib.loads((backend / "Cargo.lock").read_text())
    entries = [p for p in lock.get("package", []) if p.get("name") == "orchard"]
    if len(entries) != 1:
        found.append(f"Cargo.lock names orchard {len(entries)} times, expected once")
    for entry in entries:
        if entry.get("version") != PINNED_VERSION:
            found.append(f"Cargo.lock has orchard {entry.get('version')}, expected {PINNED_VERSION}")
        if entry.get("source") != REGISTRY:
            found.append(f"Cargo.lock takes orchard from {entry.get('source')!r}, expected the crates.io registry")
        if entry.get("checksum") != PINNED_CHECKSUM:
            found.append(f"Cargo.lock orchard checksum is {entry.get('checksum')!r}, expected {PINNED_CHECKSUM}")
    return found


def main() -> int:
    found = problems(BACKEND)
    for line in found:
        print("Orchard unpatched: FAIL: " + line)
    if found:
        return 1
    print(f"Orchard unpatched: OK: orchard {PINNED_VERSION} from crates.io, checksum {PINNED_CHECKSUM}, no redirect, no vendored copy")
    return 0


if __name__ == "__main__":
    sys.exit(main())
