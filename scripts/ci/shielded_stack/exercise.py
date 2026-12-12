"""Build the two source stacks and their single-fix controls and run the compatibility probes."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

from stack import BACKEND, BULLETPROOFS, CORE, CRATES, HERE, PIN, SWAP, VARIANTS, digest, prepare

MNEMONIC = "abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon about"

def run(args, *, env=None):
    subprocess.run(args, check=True, env=env)

def build_variant(source, root, artifacts, variant, archive):
    work = root / variant
    prepare(source, work, archive, variant)
    evidence = artifacts / variant
    evidence.mkdir(parents=True)
    backend = work / "backend"
    target = work / "target"
    env = dict(os.environ, CARGO_HOME=str(work / "cargo-home"), CARGO_TARGET_DIR=str(target),
               CARGO_NET_OFFLINE="true", RAYON_NUM_THREADS="2")
    receipt = json.loads((work / "sources.json").read_text())
    cargo = ["cargo", "+" + receipt["toolchain"], "build", "--release", "--frozen", "--offline", "--manifest-path"]
    run([*cargo, work / "probe/Cargo.toml"], env=env)
    probe = target / "release/dinero-stack-probe"
    for case in CRATES:
        fixed = variant not in ("upstream", "revert-" + case)
        result = subprocess.run([probe, case], text=True, capture_output=True, env=env)
        observed = result.stdout.strip() if fixed else result.stderr.strip()
        if result.returncode != (0 if fixed else 42) or observed != (
                f"fixed: {case}" if fixed else f"regression reproduced: {case}"):
            raise RuntimeError(f"{variant}/{case}: unexpected {result.returncode} {result.stdout} {result.stderr}")
    shutil.copy2(probe, evidence)
    shutil.copy2(work / "sources.json", evidence)
    shutil.copy2(backend / "Cargo.lock", evidence)
    receipt["regressions"] = {name: ("preserved" if variant not in ("upstream", "revert-" + name)
                                    else "reproduced") for name in CRATES}
    if not variant.startswith("revert-"):
        # The producer belongs to the harness. Older SDK commits can predate
        # its two public deterministic streams while supplying the real library.
        fixture = Path("examples/make_combined_fixture.rs")
        shutil.copyfile(CORE / BACKEND / fixture, backend / fixture)
        for project, library in ((SWAP, "libdinero_zcash_swap.a"), (BULLETPROOFS, "libbulletproofs_ffi.a")):
            run([*cargo, work / project / "Cargo.toml", "--lib"], env=env)
            shutil.copy2(work / project / "Cargo.lock", evidence / (project.name + ".lock"))
            shutil.copy2(target / "release" / library, evidence)
        vk = subprocess.check_output([probe, "vk"], text=True, env=env).strip()
        if vk != PIN["fixed_vk_sha256"]:
            raise RuntimeError(f"{variant}: incorrect derived Orchard verifying key {vk}")
        receipt["vk_sha256"] = vk
        run([*cargo, backend / "Cargo.toml", "--lib", "--examples"], env=env)
        library = target / "release/libdinero_orchard_backend.a"
        shutil.copy2(library, evidence)
        interop = evidence / "interop"
        libs = ["-framework", "Security", "-framework", "CoreFoundation", "-liconv"] if sys.platform == "darwin" else ["-lpthread", "-lm", "-ldl"]
        run([os.environ.get("CXX", "c++"), "-std=c++17", "-I", backend / "include",
             HERE / "interop.cpp", library, *libs, "-o", interop], env=env)
        vectors = evidence / "vectors"
        run([target / "release/examples/make_combined_fixture", vectors, variant], env=env)
        run([target / "release/examples/wallet_fixture_viewing_keys", vectors], env=env)
        run([interop, "verify", backend / "tests/fixtures", "historical"], env=env)
        seed = work / "public-test.seed"
        seed.write_bytes(hashlib.pbkdf2_hmac("sha512", MNEMONIC.encode(), b"mnemonic", 2048))
        identity = subprocess.check_output([interop, "identity", seed], text=True)
        if identity != (HERE / "zip32-regtest.txt").read_text():
            raise RuntimeError(f"{variant}: fixed-seed regtest identity differs")
        receipt["historical_bundles"] = ["combined-shield", "combined-spend"]
    (evidence / "result.json").write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n")

def cross_verify(artifacts):
    for maker, checker in [("upstream", "vendored"), ("vendored", "upstream")]:
        other = artifacts / checker / "vectors"
        vectors = artifacts / maker / "vectors"
        for name in ("combined-shield.bundle", "combined-spend.bundle"):
            if digest(vectors / name) == digest(other / name):
                raise RuntimeError("producers supplied identical vectors")
        run([artifacts / checker / "interop", "verify", vectors, maker])
    (artifacts / "cross-verification.json").write_text(json.dumps(
        {"verified": ["upstream-to-vendored", "vendored-to-upstream"],
         "checked": ["proofs", "signatures", "wrong signing digest", "amounts", "512-byte memos", "wrong FVK"]},
        indent=2) + "\n")

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("variant", choices=(*VARIANTS, "compare"))
    parser.add_argument("--archive", type=Path)
    parser.add_argument("--source", type=Path, default=CORE)
    parser.add_argument("--work", type=Path)
    parser.add_argument("--artifacts", type=Path, required=True)
    args = parser.parse_args()
    if args.variant == "compare":
        cross_verify(args.artifacts.resolve())
    elif args.work and args.archive:
        build_variant(args.source.resolve(), args.work.resolve(), args.artifacts.resolve(),
                      args.variant, args.archive.resolve())
    else:
        parser.error("--work and --archive are required for a build")
