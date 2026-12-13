#!/usr/bin/env python3
"""Fail a production build unless every Rust package resolves to Dinero's pinned source."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[2]
OWNED = ROOT / "rust/owned_sources"
PIN = json.loads((ROOT / "scripts/ci/shielded_stack/stack.json").read_text())
MANIFESTS = (ROOT / "rust/orchard_backend/Cargo.toml", ROOT / "rust/zcash_swap/Cargo.toml",
             ROOT / "third_party/bulletproofs_ffi/Cargo.toml")


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def require(condition, message):
    if not condition:
        raise ValueError(message)


def check():
    require(digest(OWNED / "dinero-shielded-stack.tar") == PIN["vendored_archive_sha256"],
            "owned source bundle differs from qualification pin")
    for location, directory in (
        (ROOT / "rust/.cargo/config.toml", "owned_sources/materialized/dinero-rust-sources/vendor"),
        (ROOT / "third_party/bulletproofs_ffi/.cargo/config.toml",
         "../../rust/owned_sources/materialized/bulletproofs-vendor"),
    ):
        config = tomllib.loads(location.read_text())
        require(config.get("net", {}).get("offline") is True, f"Cargo must be offline in {location}")
        require(config.get("source", {}).get("crates-io", {}).get("replace-with") == "dinero-owned",
                f"crates.io must be replaced in {location}")
        require(config.get("source", {}).get("dinero-owned", {}).get("directory") == directory,
                f"wrong owned registry path in {location}")
    for manifest, patches, lock_pin in (
        (MANIFESTS[0], {"orchard": "orchard", "halo2_proofs": "halo2_proofs"}, "vendored_lock_sha256"),
        (MANIFESTS[1], {"orchard": "orchard"}, "vendored_swap_lock_sha256"),
    ):
        graph = tomllib.loads(manifest.read_text())
        actual = graph.get("patch", {}).get("crates-io", {})
        expected = {name: {"path": f"../owned_sources/materialized/overrides/{target}"}
                    for name, target in patches.items()}
        require(actual == expected, f"wrong owned patches in {manifest}")
        require(digest(manifest.with_name("Cargo.lock")) == PIN[lock_pin],
                f"unqualified lock in {manifest.parent}")
    subprocess.run([sys.executable, str(OWNED / "materialize.py")], cwd=ROOT, check=True)
    base = OWNED / "materialized"
    with tempfile.TemporaryDirectory() as home:
        env = dict(os.environ, CARGO_HOME=home, CARGO_NET_OFFLINE="true")
        for manifest in MANIFESTS:
            vendor = (base / "bulletproofs-vendor" if manifest == MANIFESTS[2]
                      else base / "dinero-rust-sources/vendor")
            data = subprocess.check_output(["cargo", "metadata", "--locked", "--offline",
                                            "--format-version", "1", "--manifest-path", str(manifest)],
                                           env=env, cwd=manifest.parent)
            resolved = json.loads(data)
            names = set()
            for package in resolved["packages"]:
                name = package["name"]
                path = Path(package["manifest_path"]).resolve().parent
                names.add(name)
                if name in ("dinero-orchard-backend", "dinero-zcash-swap", "bulletproofs-ffi"):
                    require(path == manifest.parent, f"unexpected project source for {name}")
                elif name in ("orchard", "halo2_proofs") and package["source"] is None:
                    require(path == base / "overrides" / name, f"wrong owned patch for {name}")
                else:
                    require(path == vendor / f"{name}-{package['version']}",
                            f"package outside Dinero-owned archive: {name}")
            if manifest == MANIFESTS[0]:
                require({"orchard", "halo2_proofs", "pasta_curves", "reddsa"} <= names,
                        "incomplete shielded cryptography graph")
    print("Owned Rust source: OK: three locked projects resolve only to the pinned archive, offline")


if __name__ == "__main__":
    try:
        check()
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        print(f"Owned Rust source: FAIL: {exc}", file=sys.stderr)
        sys.exit(1)
