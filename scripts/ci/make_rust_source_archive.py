#!/usr/bin/env python3
"""Make, and check, an archive of every Rust dependency Dinero builds.

Why: Dinero takes its Rust dependencies (the Orchard library and the few
hundred packages under it) from crates.io, pinned by checksum in the lock
files. Nobody can change those packages under us, but a fresh machine can only
download them while crates.io serves them. This archive is our own copy: with
it, every Rust part of a release can be built with no network at all.

It is NOT a copy inside the source tree. Nothing here may be edited or
committed; the normal build keeps using the published, checksum-pinned
packages, and scripts/ci/check_orchard_unpatched.py forbids a vendored copy in
the tree.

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

ROOT = pathlib.Path(__file__).resolve().parents[2]
# Every Rust project the release builds. Each has its own committed lock file.
MANIFESTS = [
    "rust/orchard_backend/Cargo.toml",
    "rust/zcash_swap/Cargo.toml",
    "third_party/bulletproofs_ffi/Cargo.toml",
]
ARCHIVE = "dinero-rust-sources.tar.gz"
CONFIG = "cargo-config.toml"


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
            if lock.read_bytes() != kept.read_bytes():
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
            run(["cargo", "build", "--release", "--frozen", "--offline",
                 "--config", str(used),
                 "--manifest-path", str(ROOT / manifest),
                 "--target-dir", str(tmp / "target" / pathlib.Path(manifest).parent.name)],
                env=env, cwd=ROOT)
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
