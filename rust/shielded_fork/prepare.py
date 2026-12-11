#!/usr/bin/env python3
"""Build both shielded suites from the pinned Dinero rehearsal archive."""
import argparse
import hashlib
import sys
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parent
BUILD = ROOT / "build"
ARCHIVE_SHA256 = "99724230d5e1d43fe1a5df14f2a5a0258b441daa5a78a33c2e7d2f186e7d7167"
VERSIONS = {
    "orchard": "0.16.0", "halo2_gadgets": "0.6.0", "halo2_proofs": "0.4.0",
    "sinsemilla": "0.2.0", "reddsa": "0.6.1", "zip32": "0.3.0", "zcash_spec": "0.2.1",
}


def domain_changes():
    changes = {crate: {} for crate in VERSIONS}
    for line in (ROOT / "domains.txt").read_text().splitlines():
        if line.startswith("#") or not line.strip():
            continue
        crate, original, candidate = line.split()
        if not candidate.isascii() or (candidate.startswith("DNR2") and len(candidate) != 16):
            raise ValueError(f"invalid domain {candidate}")
        changes[crate][original] = candidate
    return changes


def fork_sources(vendor, dest):
    """Private path dependencies keep Cargo feature unification away from the legacy verifier."""
    changes = domain_changes()
    for crate, version in VERSIONS.items():
        root = dest / crate
        shutil.copytree(vendor / f"{crate}-{version}", root)
        manifest = root / "Cargo.toml"
        text = manifest.read_text()
        text = text.replace(f'name = "{crate}"', f'name = "dinero-v2-{crate}"', 1)
        for dep in VERSIONS:
            pattern = rf'^(\[(?:dev-)?dependencies\.{dep}\])$'
            text = re.sub(pattern, rf'\1\npackage = "dinero-v2-{dep}"\npath = "../{dep}"', text, flags=re.M)
        manifest.write_text(text)
        # Cargo validates the unmodified registry against its archive checksum.
        # This derived directory is a different, private path package.
        (root / ".cargo-checksum.json").unlink()
        seen = set()
        for path in (root / "src").rglob("*.rs"):
            text = path.read_text()
            updated = text
            for old, new in changes[crate].items():
                if f'"{old}"' in updated:
                    seen.add(old)
                    updated = updated.replace(f'"{old}"', f'"{new}"')
            if text != updated:
                path.write_text(updated)
        if seen != changes[crate].keys():
            raise ValueError(f"missing domains in {crate}: {changes[crate].keys() - seen}")


def byte_array(value):
    return str(list(bytes.fromhex(value)))


def replace_constant(path, name, value):
    text, count = re.subn(
        rf'((?:const|static) {name}: [^\n]+? = ).*?;\n', lambda m: m[1] + value + ';\n',
        path.read_text(), flags=re.S,
    )
    if count != 1:
        raise ValueError(f"expected one definition of {name} in {path}")
    path.write_text(text)


def exit_suite(vendor, deps):
    """The exit circuit checks historical notes and uses the native value-commitment bases."""
    packages = {"orchard": "exit-orchard", "reddsa": "exit-reddsa", "halo2_gadgets": "exit-gadgets"}
    edges = {
        "reddsa": ("dinero-exit-reddsa", "exit-reddsa"),
        "halo2_gadgets": ("dinero-exit-halo2_gadgets", "exit-gadgets"),
        "halo2_proofs": ("dinero-v2-halo2_proofs", "halo2_proofs"),
    }
    for crate, folder in packages.items():
        target = deps / folder
        shutil.copytree(vendor / f"{crate}-{VERSIONS[crate]}", target)
        (target / ".cargo-checksum.json").unlink()
        manifest = target / "Cargo.toml"
        source = manifest.read_text().replace(f'name = "{crate}"', f'name = "dinero-exit-{crate}"', 1)
        for dep, (package, path) in edges.items():
            source = re.sub(rf'^(\[(?:dev-)?dependencies\.{dep}\])$',
                            rf'\1\npackage = "{package}"\npath = "../{path}"', source, flags=re.M)
        manifest.write_text(source)
    fixed = Path("src/constants/fixed_bases")
    for fname in ("value_commit_r.rs", "value_commit_v.rs"):
        shutil.copyfile(deps / "orchard" / fixed / fname, deps / "exit-orchard" / fixed / fname)
    labels = domain_changes()
    path = deps / "exit-orchard/src/constants/fixed_bases.rs"
    path.write_text(path.read_text().replace('"z.cash:Orchard-cv"', '"' + labels["orchard"]["z.cash:Orchard-cv"] + '"'))
    # Keep the original SpendAuth base and challenge so legacy spend keys retain their meaning.
    path = deps / "exit-reddsa/src/orchard.rs"
    source = path.read_text()
    pos = source.index("impl private::Sealed<Binding> for Binding")
    path.write_text(source[:pos] + source[pos:].replace('"Zcash_RedPallasH"', '"' + labels["reddsa"]["Zcash_RedPallasH"] + '"'))
    native = (deps / "reddsa/src/orchard.rs").read_text()
    binding = re.search(r'const ORCHARD_BINDINGSIG_BASEPOINT_BYTES: \[u8; 32\] = (\[.*?\]);', native, re.S)
    replace_constant(path, "ORCHARD_BINDINGSIG_BASEPOINT_BYTES", binding[1])
    # Both private provers expose the existing aggregate commitment trapdoor only
    # to the in-process wallet that signs the single transaction-wide binding key.
    marker = "impl<P: fmt::Debug, V> Bundle<InProgress<P, Unauthorized>, V> {"
    for package in ("exit-orchard", "orchard"):
        path = deps / package / "src/builder.rs"
        source = path.read_text()
        if source.count(marker) != 1:
            raise ValueError("unexpected Orchard signing interface")
        path.write_text(source.replace(marker, marker + """
    /// The private contribution to the transaction-wide Dinero binding key.
    pub fn migration_binding_share(&self) -> &redpallas::SigningKey<Binding> {
        &self.authorization().sigs.bsk
    }
"""))


def install_tables(deps, records):
    orchard = deps / "orchard/src/constants"
    reddsa = deps / "reddsa/src/orchard.rs"
    windows = {}
    s_points = []
    for line in records.splitlines():
        kind, name, *values = line.split()
        if kind == "window":
            z, *roots = values
            windows.setdefault(name, []).append((z, "[" + ", ".join(map(byte_array, roots)) + "]"))
            continue
        x, y, encoded = values
        coords = f"({byte_array(x)}, {byte_array(y)})"
        if kind == "q":
            replace_constant(orchard / "sinsemilla.rs", name, coords)
        elif kind == "base":
            if name != "spend_auth_g_short":
                replace_constant(orchard / "fixed_bases" / f"{name}.rs", "GENERATOR", coords)
            if name in ("spend_auth_g", "value_commit_r"):
                role = "SPENDAUTH" if name == "spend_auth_g" else "BINDING"
                replace_constant(reddsa, f"ORCHARD_{role}SIG_BASEPOINT_BYTES", byte_array(encoded))
        elif kind == "s":
            if int(name) != len(s_points):
                raise ValueError("Sinsemilla table out of order")

            def field(value):
                raw = bytes.fromhex(value)
                limbs = [int.from_bytes(raw[i:i + 8], "little") for i in range(0, 32, 8)]
                return f"pallas::Base::from_raw({limbs})"

            s_points.append(f"({field(x)}, {field(y)})")
        else:
            raise ValueError(f"unknown parameter {kind}")
    if len(s_points) != 1024 or len(windows) != 7:
        raise ValueError("incomplete parameter output")
    replace_constant(deps / "sinsemilla/src/sinsemilla_s.rs", "SINSEMILLA_S",
                     "[\n" + ",\n".join(s_points) + "\n]")
    for name, rows in windows.items():
        path = orchard / "fixed_bases" / (name.removesuffix("_short") + ".rs")
        suffix = "_SHORT" if name in ("spend_auth_g_short", "value_commit_v") else ""
        zs, us = zip(*rows)
        replace_constant(path, "Z" + suffix, "[" + ", ".join(zs) + "]")
        replace_constant(path, "U" + suffix, "[\n" + ",\n".join(us) + "\n]")


def cargo_environment(home, vendor):
    home.mkdir(exist_ok=True)
    config = home / "config.toml"
    temporary = home / "config.toml.tmp"
    temporary.write_text('[net]\noffline = true\n[source.crates-io]\nreplace-with = "vendored"\n'
                         f'[source.vendored]\ndirectory = {json.dumps(str(vendor))}\n')
    temporary.replace(config)
    return {**os.environ, "CARGO_HOME": str(home), "CARGO_TARGET_DIR": str(BUILD / "target"),
            "CARGO_NET_OFFLINE": "true"}


def prepare(archive):
    with tempfile.TemporaryDirectory(dir=BUILD) as temp:
        staging = Path(temp)
        # Hash and unpack the same open file. Derive everything before publishing either suite.
        with archive.open("rb") as source:
            if hashlib.file_digest(source, "sha256").hexdigest() != ARCHIVE_SHA256:
                raise ValueError("archive does not match the pinned rehearsal source")
            source.seek(0)
            with tarfile.open(fileobj=source, mode="r:gz") as package:
                package.extractall(staging, filter="data")
        vendor = staging / "dinero-rust-sources/vendor"
        env = cargo_environment(staging / "cargo-home", vendor)
        records = subprocess.check_output(
            ["cargo", "run", "--release", "--frozen", "--manifest-path", str(ROOT / "params/Cargo.toml"),
             "--", str(ROOT / "window-hints.txt")], cwd=ROOT, env=env, text=True)
        private = staging / "deps"
        fork_sources(vendor, private)
        install_tables(private, records)
        exit_suite(vendor, private)
        previous = staging / "previous"
        previous.mkdir()
        installed = []
        try:
            for name in ("dinero-rust-sources", "deps"):
                target = BUILD / name
                if target.exists():
                    target.rename(previous / name)
                (staging / name).rename(target)
                installed.append(name)
            return cargo_environment(BUILD / "cargo-home", BUILD / "dinero-rust-sources/vendor")
        except BaseException:
            for name in reversed(installed):
                (BUILD / name).rename(staging / name)
            for saved in previous.iterdir():
                saved.rename(BUILD / saved.name)
            raise


def run(archive, test, if_current=False):
    stamp = BUILD / "prepared.sha256"
    inputs = ("prepare.py", "domains.txt", "window-hints.txt", "params/src/main.rs", "params/Cargo.toml", "params/Cargo.lock")
    revision = hashlib.sha256(b"".join((ROOT / name).read_bytes() for name in inputs)).hexdigest()
    with archive.open("rb") as source:
        if hashlib.file_digest(source, "sha256").hexdigest() != ARCHIVE_SHA256:
            raise ValueError("archive does not match the pinned rehearsal source")
    if (if_current and stamp.is_file() and stamp.read_text() == revision
            and (BUILD / "deps/exit-orchard/Cargo.toml").is_file()
            and (BUILD / "dinero-rust-sources/vendor").is_dir()):
        environment = cargo_environment(BUILD / "cargo-home", BUILD / "dinero-rust-sources/vendor")
    else:
        environment = prepare(archive)
        stamp.write_text(revision)
    if test:
        subprocess.run([sys.executable, str(ROOT / "tests/check_wire.py")], check=True)
        for manifest in (ROOT / "Cargo.toml", ROOT.parent / "orchard_backend/Cargo.toml"):
            subprocess.run(["cargo", "test", "--release", "--frozen", "--lib", "--manifest-path", str(manifest)],
                           cwd=ROOT, env=environment, check=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--test", action="store_true", help="run the release-profile tests offline")
    parser.add_argument("--if-current", action="store_true", help="reuse the prepared suites for concurrent target builds")
    args = parser.parse_args()
    BUILD.mkdir(exist_ok=True)
    # Concurrent preparations use one private workspace per checkout. Closing
    # the file releases the OS lock, including after an interrupted process.
    with (BUILD / "prepare.lock").open("a+b") as lock:
        if os.name == "nt":
            import msvcrt
            lock.seek(0)
            msvcrt.locking(lock.fileno(), msvcrt.LK_LOCK, 1)
        else:
            import fcntl
            fcntl.flock(lock.fileno(), fcntl.LOCK_EX)
        run(args.archive, args.test, args.if_current)
