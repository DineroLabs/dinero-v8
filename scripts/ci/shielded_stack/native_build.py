"""Build the release regtest daemon in a disposable checkout and record its identity."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tomllib

from stack import BACKEND, CORE, HERE, PIN, REGISTRY, digest, prepare, require_digest, unpack

def build_mobile_peer(source, build, out, env):
    # Compile only the dedicated regtest entry point with the same fixed
    # catalog-commitment schedule as the mobile test executable.
    fixture = source / "tests/daemon/orchard_wallet_cycle_daemon.cpp"
    original = fixture.read_bytes()
    call = b"dinero::consensus::ConfigureOrchardRelease(isolated, 102, 1);"
    if original.count(call) != 1:
        raise ValueError("unrecognized regtest peer profile")
    target = "test_orchard_coupled_cycle_daemon"
    try:
        fixture.write_bytes((HERE / "mobile_profile.h").read_bytes() + b"\n" +
                            original.replace(call, b"dinero::ConfigureMobileOrchardProfile(isolated);"))
        subprocess.run(["cmake", "--build", build, "--target", target, "--parallel",
                        env.get("BUILD_JOBS", "4")], env=env, check=True)
        shutil.copy2(build / target, out / "test_orchard_mobile_cycle_daemon")
    finally:
        fixture.write_bytes(original)

def prior_home(source, archive, checksum, out):
    require_digest(archive, checksum)
    out.mkdir(parents=True, exist_ok=False)
    unpack(archive, out)
    base = out / "dinero-rust-sources"
    for project in (BACKEND, Path("rust/zcash_swap"), Path("third_party/bulletproofs_ffi")):
        if (base / "locks" / project / "Cargo.lock").read_bytes() != (source / project / "Cargo.lock").read_bytes():
            raise ValueError(f"published archive does not match {project}")
    home = out / "cargo-home"
    home.mkdir()
    (home / "config.toml").write_text('[net]\noffline=true\n[source.crates-io]\nreplace-with="archive"\n'
        '[source.archive]\ndirectory=' + json.dumps(str(base / "vendor")) + '\n')

def owned_graph(source, work, env):
    # The selected release graph is already in the checkout: build it from an
    # empty Cargo home after the checkout's own checker passes, without edits.
    (work / "cargo-home").mkdir(parents=True, exist_ok=False)
    env.pop("DINERO_SHIELDED_QUALIFICATION", None)
    subprocess.run(["python3", "-B", source / "scripts/ci/check_owned_rust_sources.py"],
                   cwd=source, env=env, check=True)
    if subprocess.check_output(["git", "-C", source, "status", "--porcelain", "--ignore-submodules=all"]):
        raise ValueError("owned SDK source checkout has local changes")
    return env

def stage(args):
    source, work = args.source.resolve(), args.work.resolve()
    archive = args.archive.resolve()
    version = tomllib.loads((source / BACKEND / "rust-toolchain.toml").read_text())["toolchain"]["channel"]
    env = dict(os.environ, CARGO_HOME=str(work / "cargo-home"), CARGO_NET_OFFLINE="true",
               RUSTUP_TOOLCHAIN=version)
    owned = source / "rust/owned_sources/dinero-shielded-stack.tar"
    if args.variant == "vendored" and owned.is_file():
        # The selected release graph is already in the checkout. Rewriting
        # Cargo.toml or deleting .cargo/config.toml would dirty the SDK source.
        require_digest(archive, PIN["vendored_archive_sha256"])
        require_digest(owned, PIN["vendored_archive_sha256"])
        require_digest(source / BACKEND / "Cargo.lock", PIN["vendored_lock_sha256"])
        return owned_graph(source, work, env)
    if args.variant == "prior":
        if not args.sha256:
            raise ValueError("expected published release archive SHA-256")
        if owned.is_file():
            # From v8.2.10 a release's locks select Dinero-owned Orchard and
            # Halo 2, so they differ from the stock locks in its published
            # archive. Its bundle must carry that archive; its own checker
            # then proves every package resolves to those bytes, offline.
            require_digest(archive, args.sha256)
            with tarfile.open(owned) as bundle, bundle.extractfile(REGISTRY) as carried:
                if hashlib.file_digest(carried, "sha256").hexdigest() != args.sha256:
                    raise ValueError("previous release bundle does not carry its published archive")
            return owned_graph(source, work, env)
        prior_home(source, archive, args.sha256, work)
    else:
        prepare(source, work, archive, args.variant, install=True)
    env["DINERO_SHIELDED_QUALIFICATION"] = "1"
    return env

def arguments(ap):
    ap.add_argument("variant", choices=("prior", "upstream", "vendored"))
    for key in ("source", "work", "archive", "openssl", "output"):
        ap.add_argument("--" + key, type=Path, required=True)
    ap.add_argument("--sha256")

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    arguments(ap)
    a = ap.parse_args()
    env = stage(a)
    source, work, out = a.source.resolve(), a.work.resolve(), a.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    build = work / "native"
    opts = ["-DCMAKE_BUILD_TYPE=Release", "-DBUILD_TESTING=ON", "-DENABLE_TESTS=ON",
            "-DDINERO_ENABLE_COMPACT_REGTEST=ON", "-DDINERO_BUILD_ORCHARD_BACKEND=ON",
            "-DDINERO_BUILD_QT=OFF", "-DDINERO_BUILD_MINER=OFF", "-DDINERO_BUILD_SEEDER=OFF",
            "-DDINERO_USE_VENDORED_DEPS=ON", "-DENABLE_GRPC=OFF", "-DENABLE_GPU_MINING=OFF",
            "-DDINERO_ENABLE_PORTMAPPING=OFF", "-DDINERO_VENDORED_OPENSSL_DIR=" + str(a.openssl.resolve())]
    if shutil.which("ccache"):
        opts += ["-DCMAKE_C_COMPILER_LAUNCHER=ccache", "-DCMAKE_CXX_COMPILER_LAUNCHER=ccache"]
    subprocess.run(["cmake", "-S", source, "-B", build, "-G", "Ninja", *opts], check=True, env=env)
    names = ["dinerod", "test_orchard_wallet_cycle_daemon"]
    history = ["test_header_real_mainnet_replay", "test_orchard_state_transition", "test_orchard_block_staging"]
    subprocess.run(["cmake", "--build", build, "--target", *names, *history, "--parallel", os.environ.get("BUILD_JOBS", "4")],
                   check=True, env=env)
    subprocess.run(["ctest", "--test-dir", build, "--no-tests=error", "--output-on-failure", "-R",
                    "^(HeaderRealMainnetReplay|OrchardStateTransition|OrchardBlockStaging)$",
                    "--output-junit", out / "historical-decisions.xml"], check=True, env=env)
    import xml.etree.ElementTree as ET
    cases = {c.get("name") for c in ET.parse(out / "historical-decisions.xml").iter("testcase") if c.get("status") == "run"}
    if cases != {"HeaderRealMainnetReplay", "OrchardStateTransition", "OrchardBlockStaging"}:
        raise ValueError("incomplete historical decision suite")
    for name in names:
        shutil.copy2(build / name, out)
    build_mobile_peer(source, build, out, env)
    names.append("test_orchard_mobile_cycle_daemon")
    (out / "build.json").write_text(json.dumps(dict(source=subprocess.check_output(
        ["git", "-C", source, "rev-parse", "HEAD"], text=True).strip(), variant=a.variant,
        archive_sha256=digest(a.archive), lock_sha256=digest(source / BACKEND / "Cargo.lock"),
        binaries={name: digest(out / name) for name in names}), indent=2) + "\n")

if __name__ == "__main__":
    main()
