#!/usr/bin/env python3
"""Make, and check, an archive of every Rust dependency Dinero builds.

For Option A release sources, the repository contains a SHA-256-pinned
Dinero-owned source bundle. This tool copies its registry archive byte for
byte and verifies production builds against the bundle with no network or
cache. Earlier release sources retain the historical cargo-vendor path.

  make    <out-dir>   collect the sources and write
                      <out-dir>/dinero-rust-sources.tar.gz, its .sha256, and
                      FILES.sha256 (one line per file inside the archive)
  verify  <archive>   unpack into a temporary directory and build every Rust
                      project from it alone: --offline, --frozen, with an
                      empty cargo home, so nothing can come from a cache or
                      the network

The archive is reproducible: files are sorted, and owners, permissions and
times are fixed, so the same lock files give the same bytes.
"""
import argparse
import gzip
import hashlib
import io
import os
import pathlib
import shutil
import subprocess
import sys
import tarfile
import tempfile
import json

ROOT = pathlib.Path(__file__).resolve().parents[2]
# Every Rust project the release builds. Each has its own committed lock file.
MANIFESTS = [
    "rust/orchard_backend/Cargo.toml",
    "rust/zcash_swap/Cargo.toml",
    "third_party/bulletproofs_ffi/Cargo.toml",
]
ARCHIVE = "dinero-rust-sources.tar.gz"
CONFIG = "cargo-config.toml"
OWNED_BUNDLE = ROOT / "rust/owned_sources/dinero-shielded-stack.tar"
OWNED_MATERIALIZER = ROOT / "rust/owned_sources/materialize.py"
PINS = ROOT / "scripts/ci/shielded_stack/stack.json"


def run(cmd, **kw):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    return subprocess.run(cmd, check=True, **kw)


def sha256(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def files_under(base: pathlib.Path):
    return sorted(p for p in base.rglob("*") if p.is_file() or p.is_symlink())


def make(out: pathlib.Path) -> int:
    out.mkdir(parents=True, exist_ok=True)
    if OWNED_BUNDLE.is_file():
        pins = json.loads(PINS.read_text())
        if sha256(OWNED_BUNDLE) != pins["vendored_archive_sha256"]:
            raise ValueError("wrong Dinero-owned Rust source bundle")
        with tarfile.open(OWNED_BUNDLE) as bundle:
            source = bundle.extractfile("dinero-rust-sources.tar.gz").read()
        if hashlib.sha256(source).hexdigest() != pins["upstream_archive_sha256"]:
            raise ValueError("wrong archived registry source")
        (out / ARCHIVE).write_bytes(source)
        with tarfile.open(fileobj=io.BytesIO(source), mode="r:gz") as archive:
            listing = archive.extractfile("dinero-rust-sources/FILES.sha256").read()
        (out / "FILES.sha256").write_bytes(listing)
        (out / (ARCHIVE + ".sha256")).write_text(f"{pins['upstream_archive_sha256']}  {ARCHIVE}\n")
        packages = len({line.split("  ", 1)[1].split("/")[1]
                        for line in listing.decode().splitlines() if "  vendor/" in line})
        print(f"Rust source archive: {out / ARCHIVE} ({len(source)} bytes, {packages} packages)")
        print(f"sha256 {pins['upstream_archive_sha256']}")
        return 0
    with tempfile.TemporaryDirectory() as tmp:
        stage = pathlib.Path(tmp) / "dinero-rust-sources"
        stage.mkdir()
        cmd = ["cargo", "vendor", "--locked", "--versioned-dirs",
               "--manifest-path", str(ROOT / MANIFESTS[0])]
        for extra in MANIFESTS[1:]:
            cmd += ["--sync", str(ROOT / extra)]
        cmd.append(str(stage / "vendor"))
        done = run(cmd, stdout=subprocess.PIPE, text=True, cwd=ROOT)
        # cargo prints the source replacement it expects. Keep it with the
        # archive, pointing at the directory next to it.
        config = done.stdout.replace(str(stage / "vendor"), "vendor")
        if "[source.crates-io]" not in config or "vendored-sources" not in config:
            print("cargo vendor did not print a source replacement", file=sys.stderr)
            return 1
        (stage / CONFIG).write_text(config)
        for manifest in MANIFESTS:
            lock = ROOT / manifest.replace("Cargo.toml", "Cargo.lock")
            dest = stage / "locks" / manifest.replace("Cargo.toml", "Cargo.lock")
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(lock, dest)
        listing = "".join(
            f"{sha256(p)}  {p.relative_to(stage).as_posix()}\n" for p in files_under(stage))
        (stage / "FILES.sha256").write_text(listing)
        (out / "FILES.sha256").write_text(listing)

        archive = out / ARCHIVE
        with open(archive, "wb") as raw:
            # mtime=0 in the gzip header and in every entry: same input, same bytes.
            with gzip.GzipFile(fileobj=raw, mode="wb", mtime=0, filename="") as zipped:
                with tarfile.open(fileobj=zipped, mode="w", format=tarfile.PAX_FORMAT) as tar:
                    for path in files_under(stage):
                        info = tar.gettarinfo(str(path), arcname=str(
                            pathlib.Path("dinero-rust-sources") / path.relative_to(stage)))
                        info.uid = info.gid = 0
                        info.uname = info.gname = ""
                        info.mtime = 0
                        info.mode = 0o755 if info.mode & 0o100 else 0o644
                        info.pax_headers = {}
                        if info.isfile():
                            with open(path, "rb") as f:
                                tar.addfile(info, f)
                        else:
                            tar.addfile(info)
    digest = sha256(archive)
    (out / (ARCHIVE + ".sha256")).write_text(f"{digest}  {ARCHIVE}\n")
    packages = len({line.split("  ", 1)[1].split("/")[1]
                    for line in listing.splitlines() if "  vendor/" in line})
    print(f"Rust source archive: {archive} ({archive.stat().st_size} bytes, {packages} packages)")
    print(f"sha256 {digest}")
    return 0


def verify(archive: pathlib.Path) -> int:
    owned = OWNED_BUNDLE.is_file()
    if owned:
        pins = json.loads(PINS.read_text())
        if sha256(archive) != pins["upstream_archive_sha256"]:
            raise ValueError("archive differs from the Dinero-owned source pin")
        run([sys.executable, str(OWNED_MATERIALIZER)], cwd=ROOT)
    recorded = archive.with_name(archive.name + ".sha256")
    if recorded.exists() and recorded.read_text().split()[0] != sha256(archive):
        print("Rust source archive: FAIL: the archive does not match its recorded sha256", file=sys.stderr)
        return 1
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        with tarfile.open(archive) as tar:
            tar.extractall(tmp, filter="data")
        base = tmp / "dinero-rust-sources"
        for line in (base / "FILES.sha256").read_text().splitlines():
            digest, name = line.split("  ", 1)
            if not (base / name).is_file() or sha256(base / name) != digest:
                print(f"Rust source archive: FAIL: {name} does not match FILES.sha256", file=sys.stderr)
                return 1
        for manifest in MANIFESTS:
            lock = ROOT / manifest.replace("Cargo.toml", "Cargo.lock")
            kept = base / "locks" / manifest.replace("Cargo.toml", "Cargo.lock")
            if owned and manifest.startswith("rust/orchard_backend/"):
                if sha256(lock) != pins["vendored_lock_sha256"]:
                    raise ValueError("production Orchard lock differs from the qualified owned graph")
            elif owned and manifest.startswith("rust/zcash_swap/"):
                if sha256(lock) != pins["vendored_swap_lock_sha256"]:
                    raise ValueError("production swap lock differs from the qualified owned graph")
            elif lock.read_bytes() != kept.read_bytes():
                print(f"Rust source archive: FAIL: it was made for another {lock.relative_to(ROOT)}", file=sys.stderr)
                return 1
        config = (base / CONFIG).read_text().replace(
            'directory = "vendor"', f'directory = "{(base / "vendor").as_posix()}"')
        used = tmp / "used-config.toml"
        used.write_text(config)
        env = dict(os.environ)
        env["CARGO_HOME"] = str(tmp / "empty-cargo-home")   # no registry, no cache
        env["CARGO_NET_OFFLINE"] = "true"
        (tmp / "empty-cargo-home").mkdir()
        for manifest in MANIFESTS:
            cmd = ["cargo", "build", "--release", "--frozen", "--offline"]
            if not owned:
                cmd += ["--config", str(used)]
            run([*cmd,
                 "--manifest-path", str(ROOT / manifest),
                 "--target-dir", str(tmp / "target" / pathlib.Path(manifest).parent.name)],
                env=env, cwd=(ROOT / manifest).parent if owned else ROOT)
    if owned:
        print("Rust source archive: OK: every Rust project built from the pinned Dinero bundle, with no network and no cache")
    else:
        print("Rust source archive: OK: every Rust project built from the archive alone, with no network and no cache")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("make").add_argument("out", type=pathlib.Path)
    sub.add_parser("verify").add_argument("archive", type=pathlib.Path)
    args = parser.parse_args()
    return make(args.out) if args.command == "make" else verify(args.archive)


if __name__ == "__main__":
    sys.exit(main())
