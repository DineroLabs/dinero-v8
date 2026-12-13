"""Materialize one isolated qualification build from its pinned source bytes."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tomllib

HERE = Path(__file__).resolve().parent
CORE = HERE.parents[2]
BACKEND = Path("rust/orchard_backend")
SWAP = Path("rust/zcash_swap")
BULLETPROOFS = Path("third_party/bulletproofs_ffi")
PIN = json.loads((HERE / "stack.json").read_text())
CRATES = {"orchard": "0.16.0", "halo2_proofs": "0.4.0"}
REGISTRY = "dinero-rust-sources.tar.gz"
VARIANTS = ("upstream", "vendored", "revert-orchard", "revert-halo2_proofs")
OWNED_PATCH = ('\n[patch.crates-io]\n'
               'orchard = { path = "../owned_sources/materialized/overrides/orchard" }\n'
               'halo2_proofs = { path = "../owned_sources/materialized/overrides/halo2_proofs" }\n')
OWNED_SWAP_PATCH = ('\n[patch.crates-io]\n'
                    'orchard = { path = "../owned_sources/materialized/overrides/orchard" }\n')

def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()

def require_digest(path, expected):
    if digest(path) != expected:
        raise ValueError(f"{path.name}: expected SHA-256 {expected}")

def unpack(path, dest):
    with tarfile.open(path) as tar:
        # Both archive formats consist entirely of pinned, regular source files.
        for item in tar:
            if not item.isfile() and not item.isdir():
                raise ValueError(f"unexpected archive member: {item.name}")
        tar.extractall(dest, filter="data")

def package_lock(path):
    return {(p["name"], p["version"]): (p.get("source"), p.get("checksum"))
            for p in tomllib.loads(path.read_text())["package"]}

def remove_owned_patch(manifest, patch):
    text = manifest.read_text()
    if text.count(patch) != 1:
        raise ValueError(f"production patch drift in {manifest}")
    manifest.write_text(text.replace(patch, "\n"))

def prepare(source, out, archive, variant, install=False):
    # Installing selects a build in a disposable checkout. Default use copies the
    # backend and never edits the checkout being qualified.
    if install and source == CORE:
        raise ValueError("use a separate disposable Core checkout for --install")
    out.mkdir(parents=True, exist_ok=False)
    if variant == "upstream":
        require_digest(archive, PIN["upstream_archive_sha256"])
        registry = archive
    else:
        require_digest(archive, PIN["vendored_archive_sha256"])
        unpack(archive, out / "bundle")
        registry = out / "bundle" / REGISTRY
        require_digest(registry, PIN["upstream_archive_sha256"])
    unpack(registry, out)
    base = out / "dinero-rust-sources"
    vendor = base / "vendor"
    original = source / BACKEND
    release_lock = original / "Cargo.lock"
    production = digest(release_lock) == PIN["vendored_lock_sha256"]
    if production:
        require_digest(source / "rust/owned_sources/dinero-shielded-stack.tar", PIN["vendored_archive_sha256"])
        require_digest(source / SWAP / "Cargo.lock", PIN["vendored_swap_lock_sha256"])
        if not (source / "rust/.cargo/config.toml").is_file():
            raise ValueError("production source lacks its offline Cargo configuration")
        stock_lock = base / "locks" / BACKEND / "Cargo.lock"
    else:
        stock_lock = release_lock
    require_digest(stock_lock, PIN["upstream_lock_sha256"])
    for locked in (base / "locks").rglob("Cargo.lock"):
        rel = locked.relative_to(base / "locks")
        if production and rel in (BACKEND / "Cargo.lock", SWAP / "Cargo.lock"):
            continue
        if locked.read_bytes() != (source / rel).read_bytes():
            raise ValueError(f"release lock drift in {locked.relative_to(base / 'locks')}")
    # Each variant starts with a fresh Cargo home and a new target directory.
    home = out / "cargo-home"
    home.mkdir()
    config = '[net]\noffline = true\n[source.crates-io]\nreplace-with = "archive"\n[source.archive]\ndirectory = ' + json.dumps(str(vendor)) + '\n'
    (home / "config.toml").write_text(config)
    backend = original if install else out / "backend"
    if not install:
        shutil.copytree(original, backend, ignore=shutil.ignore_patterns("target", ".git"))
    if production:
        remove_owned_patch(backend / "Cargo.toml", OWNED_PATCH)
        shutil.copyfile(stock_lock, backend / "Cargo.lock")
        # The qualification variants use the selected archive in a fresh
        # CARGO_HOME. A disposable Core checkout must not override that graph.
        if install:
            (source / "rust/.cargo/config.toml").unlink()
            (source / "third_party/bulletproofs_ffi/.cargo/config.toml").unlink()
    probe = out / "probe"
    shutil.copytree(HERE / "probe", probe)
    suffix = ""
    if variant != "upstream":
        suffix = "\n[patch.crates-io]\n"
        for name, version in CRATES.items():
            local = out / "overrides" / name
            shutil.copytree(vendor / f"{name}-{version}", local)
            (local / ".cargo-checksum.json").unlink()
            if variant != "revert-" + name:
                subprocess.run(["git", "apply", "--whitespace=error", str(out / "bundle" / (name + ".patch"))],
                               cwd=local, check=True)
            suffix += f"{name} = {{ path = {json.dumps(str(local))} }}\n"
        with (backend / "Cargo.toml").open("a") as f:
            f.write(suffix)
        lock = out / "bundle" / "Cargo.lock"
        require_digest(lock, PIN["vendored_lock_sha256"])
        # Exactly the two path origins may change. Every version and all other
        # registry checksums must still agree with the release.
        graph = package_lock(stock_lock)
        for name, version in CRATES.items():
            graph[name, version] = (None, None)
        if graph != package_lock(lock):
            raise ValueError("vendored dependency graph differs from release pins")
        shutil.copyfile(lock, backend / "Cargo.lock")
    manifest = probe / "Cargo.toml"
    manifest.write_text(manifest.read_text().replace('"BACKEND_PATH"', json.dumps(str(backend))) + suffix)
    # Add only the probe root to the real release lock. Cargo drops the backend's
    # dev-dependency edges here. No package version or origin may change.
    shutil.copyfile(backend / "Cargo.lock", probe / "Cargo.lock")
    env = dict(os.environ, CARGO_HOME=str(home), CARGO_NET_OFFLINE="true", CARGO_TARGET_DIR=str(out / "target"))
    toolchain = tomllib.loads((backend / "rust-toolchain.toml").read_text())["toolchain"]["channel"]
    meta = subprocess.check_output(["cargo", "+" + toolchain, "metadata", "--format-version", "1", "--offline",
                                    "--manifest-path", str(manifest)], env=env, cwd=out)
    wanted = package_lock(backend / "Cargo.lock")
    probe_graph = package_lock(probe / "Cargo.lock")
    probe_graph.pop(("dinero-stack-probe", "0.1.0"))
    if probe_graph != wanted:
        raise ValueError("probe graph does not match staged backend")
    resolved = json.loads(meta)
    origins = {}
    for p in resolved["packages"]:
        if p["name"] in ("dinero-stack-probe", "dinero-orchard-backend"):
            continue
        root = Path(p["manifest_path"]).parent
        local = variant != "upstream" and p["name"] in CRATES
        expected = out / "overrides" / p["name"] if local else vendor / (p["name"] + "-" + p["version"])
        if root != expected or (p["source"] is None) != local:
            raise ValueError(f"wrong source for {p['id']}: {root}")
        origins[f"{p['name']}@{p['version']}"] = str(expected.relative_to(out))
    other_locks = {}
    if variant in ("upstream", "vendored"):
        for rel in (SWAP, BULLETPROOFS):
            project = source / rel if install else out / rel
            if not install:
                shutil.copytree(source / rel, project, ignore=shutil.ignore_patterns("target", ".git"))
            if production and rel == SWAP:
                remove_owned_patch(project / "Cargo.toml", OWNED_SWAP_PATCH)
                shutil.copyfile(base / "locks" / rel / "Cargo.lock", project / "Cargo.lock")
            lock = project / "Cargo.lock"
            if rel == SWAP and variant == "vendored":
                # The separate swap library consumes Orchard without Halo 2.
                # Its own lock must select the same owned Orchard source.
                with (project / "Cargo.toml").open("a") as f:
                    f.write('\n[patch.crates-io]\norchard = { path = ' +
                            json.dumps(str(out / "overrides/orchard")) + ' }\n')
                graph = package_lock(lock)
                graph["orchard", CRATES["orchard"]] = (None, None)
                subprocess.run(["cargo", "+" + toolchain, "metadata", "--offline", "--format-version", "1",
                                "--manifest-path", project / "Cargo.toml"], env=env, stdout=subprocess.DEVNULL, check=True)
                require_digest(lock, PIN["vendored_swap_lock_sha256"])
                if package_lock(lock) != graph:
                    raise ValueError("swap dependency graph differs from its release pins")
            other_locks[str(rel)] = digest(lock)
    receipt = dict(variant=variant, archive_sha256=digest(archive), lock_sha256=digest(backend / "Cargo.lock"),
                   toolchain=toolchain, resolved=origins, other_release_locks=other_locks)
    (out / "sources.json").write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n")

if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("variant", choices=VARIANTS)
    ap.add_argument("archive", type=Path)
    ap.add_argument("output", type=Path)
    ap.add_argument("--source", type=Path, default=CORE)
    ap.add_argument("--install", action="store_true", help="stage the selected manifest in the disposable source checkout")
    args = ap.parse_args()
    prepare(args.source.resolve(), args.output.resolve(), args.archive.resolve(), args.variant, args.install)
