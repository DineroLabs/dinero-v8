#!/usr/bin/env python3
"""Unpack and verify the release's pinned Dinero-owned Rust source graph.

The archive is committed with the release source. No Cargo build may fall back
to crates.io: the repository Cargo config is offline and points only at this
materialized registry. The two reviewed source corrections are applied to
private path crates; all other packages remain checksum-pinned archive copies.
"""
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import tomllib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
TOOLS = ROOT / "scripts/ci/shielded_stack"
sys.path.insert(0, str(TOOLS))
from owned_patches import apply_patch, verify_patch

PIN = json.loads((TOOLS / "stack.json").read_text())
BUNDLE = HERE / "dinero-shielded-stack.tar"
OUTPUT = HERE / "materialized"
MEMBERS = {"dinero-rust-sources.tar.gz", "orchard.patch", "halo2_proofs.patch", "Cargo.lock"}
CRATES = {"orchard": "0.16.0", "halo2_proofs": "0.4.0"}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def files_hashes(base):
    return {p.relative_to(base).as_posix(): sha(p.read_bytes())
            for p in base.rglob("*") if p.is_file() and p.name != "CONTENTS.sha256"}


def check_existing():
    listing = OUTPUT / "CONTENTS.sha256"
    if not listing.is_file():
        return False
    for name in CRATES:
        verify_patch(name, OUTPUT / "overrides" / name)
    expected = json.loads(listing.read_text())
    if expected != files_hashes(OUTPUT):
        raise ValueError("materialized owned Rust source has changed; remove it and rerun materialize.py")
    return True


def unpack_registry(data, destination):
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as archive:
        seen = set()
        for member in archive:
            rel = Path(member.name)
            if member.name in seen or rel.is_absolute() or ".." in rel.parts:
                raise ValueError(f"unsafe or duplicate registry member: {member.name}")
            seen.add(member.name)
            if member.isdir():
                continue
            if not member.isfile() or not rel.parts or rel.parts[0] != "dinero-rust-sources":
                raise ValueError(f"unexpected registry member: {member.name}")
            path = destination / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(archive.extractfile(member).read())
    base = destination / "dinero-rust-sources"
    listed = {}
    for line in (base / "FILES.sha256").read_text().splitlines():
        digest, rel = line.split("  ", 1)
        if rel in listed or Path(rel).is_absolute() or ".." in Path(rel).parts:
            raise ValueError("unsafe or duplicate checksum entry")
        listed[rel] = digest
    actual = {p.relative_to(base).as_posix(): sha(p.read_bytes())
              for p in base.rglob("*") if p.is_file() and p.name != "FILES.sha256"}
    if listed != actual:
        raise ValueError("registry source does not match FILES.sha256")
    return base


def materialize():
    if sha(BUNDLE.read_bytes()) != PIN["vendored_archive_sha256"]:
        raise ValueError("wrong Dinero owned-source bundle SHA-256")
    if check_existing():
        print("Owned Rust source: OK (existing materialization verified)")
        return
    with tarfile.open(BUNDLE, "r:") as archive:
        names = archive.getnames()
        if len(names) != len(MEMBERS) or set(names) != MEMBERS or not all(m.isfile() for m in archive):
            raise ValueError("unexpected owned-source bundle members")
        payload = {name: archive.extractfile(name).read() for name in MEMBERS}
    if sha(payload["dinero-rust-sources.tar.gz"]) != PIN["upstream_archive_sha256"]:
        raise ValueError("wrong archived registry SHA-256")
    if sha(payload["Cargo.lock"]) != PIN["vendored_lock_sha256"]:
        raise ValueError("wrong owned backend lock SHA-256")
    if payload["Cargo.lock"] != (ROOT / "rust/orchard_backend/Cargo.lock").read_bytes():
        raise ValueError("production backend lock differs from owned-source bundle")
    if sha((ROOT / "rust/zcash_swap/Cargo.lock").read_bytes()) != PIN["vendored_swap_lock_sha256"]:
        raise ValueError("production swap lock differs from qualified owned graph")
    with tempfile.TemporaryDirectory(prefix="materializing-", dir=HERE) as temp:
        stage = Path(temp)
        base = unpack_registry(payload["dinero-rust-sources.tar.gz"], stage)
        # Cargo 1.75 (the Bulletproofs FFI MSRV) parses every manifest in a
        # directory source, including unrelated newer edition-2024 crates.
        # Give that project only the packages selected by its committed lock.
        bulletproofs_lock = tomllib.loads((ROOT / "third_party/bulletproofs_ffi/Cargo.lock").read_text())
        bulletproofs_vendor = stage / "bulletproofs-vendor"
        bulletproofs_vendor.mkdir()
        for package in bulletproofs_lock["package"]:
            if package.get("source", "").startswith("registry+"):
                name = f"{package['name']}-{package['version']}"
                shutil.copytree(base / "vendor" / name, bulletproofs_vendor / name)
        for name, version in CRATES.items():
            override = stage / "overrides" / name
            shutil.copytree(base / "vendor" / f"{name}-{version}", override)
            (override / ".cargo-checksum.json").unlink()
            patch = stage / (name + ".patch")
            patch.write_bytes(payload[name + ".patch"])
            apply_patch(name, override, patch)
            patch.unlink()
        (stage / "CONTENTS.sha256").write_text(json.dumps(files_hashes(stage), sort_keys=True) + "\n")
        try:
            os.rename(stage, OUTPUT)
        except FileExistsError:
            if not check_existing():
                raise
    print("Owned Rust source: OK (archive, registry, patches and lock verified)")


if __name__ == "__main__":
    try:
        materialize()
    except (OSError, ValueError, subprocess.CalledProcessError, tarfile.TarError) as exc:
        print(f"Owned Rust source: FAIL: {exc}", file=sys.stderr)
        sys.exit(1)
