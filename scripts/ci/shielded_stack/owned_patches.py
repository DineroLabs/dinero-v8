"""Apply the reviewed Dinero changes in a crate directory, even inside a checkout."""
import hashlib
import os
from pathlib import Path
import subprocess

# SHA-256 of the file after applying each patch in the pinned source bundle.
# These are independent of the inventory made by the local unpacker.
PATCHED = {
    "orchard": ("src/pczt/prover.rs", "3db2566e535fff6f919b880e65dfb773232f890bf423fdf2f99fd5efe0e2dcdf"),
    "halo2_proofs": ("src/plonk/error.rs", "1adb17ead9bf762b8882b142898664b955c27488db05e6e3551d4809f3418131"),
}


def verify_patch(name: str, crate: Path) -> None:
    relative, expected = PATCHED[name]
    if hashlib.sha256((crate / relative).read_bytes()).hexdigest() != expected:
        raise ValueError(f"{name}: expected reviewed change in {relative}. "
                         "Recreate the generated Rust sources in a clean build directory.")


def apply_patch(name: str, crate: Path, patch: Path) -> None:
    # Git can silently skip a diff relative to a nested directory when it
    # discovers a parent repository. Operate on just the unpacked files.
    env = os.environ.copy()
    for key in ("GIT_DIR", "GIT_WORK_TREE", "GIT_COMMON_DIR", "GIT_INDEX_FILE"):
        env.pop(key, None)
    env["GIT_CEILING_DIRECTORIES"] = str(crate.resolve().parent)
    subprocess.run(["git", "-c", "core.autocrlf=false", "apply", "--whitespace=error",
                    str(patch.resolve())], cwd=crate, env=env, check=True)
    verify_patch(name, crate)
