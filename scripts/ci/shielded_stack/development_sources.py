"""Materialize the source archives for the hosted development wallet rehearsal."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import tomllib

from acquire import candidate_sources
from stack import BACKEND, PIN, REGISTRY, require_digest

PRIOR = "4f1f85ead799bda987e006bcdaee0e570ac243bd"
RUN = "46960898595"
CHECKSUM = "d4f192d2b1a095c313482ddd1e1e2ffaa908bc4adad7961f75d76ab5dbbcf219"
REPO = "DineroLabs/dinero-v8"


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    for name in ("fork", "prior", "out"):
        ap.add_argument(name, type=Path)
    a = ap.parse_args()
    prior, out = a.prior.resolve(), a.out.resolve()
    if subprocess.check_output(["git", "-C", prior, "rev-parse", "HEAD"], text=True).strip() != PRIOR:
        raise ValueError("wrong development funding revision")
    revision = candidate_sources(a.fork.resolve(), out)
    with tempfile.TemporaryDirectory() as staging:
        staging = Path(staging)
        original = staging / "original"
        run = subprocess.run(["gh", "run", "download", RUN, "--repo", REPO, "--name",
                              "dinero-rust-sources-" + PRIOR, "--dir", original])
        if run.returncode == 0:
            if (original / "source-commit.txt").read_text().strip() != PRIOR:
                raise ValueError("wrong source commit in the funding archive")
            archive = original / REGISTRY
            origin = f"https://github.com/{REPO}/actions/runs/{RUN}"
        else:
            # GitHub expires run artifacts. Recreate the identical bytes from the pinned tag.
            pin = tomllib.loads((prior / BACKEND / "rust-toolchain.toml").read_text())["toolchain"]["channel"]
            subprocess.run(["rustup", "toolchain", "install", pin, "--profile", "minimal"], check=True)
            rebuilt = staging / "rebuilt"
            subprocess.run(["python3", prior / "scripts/ci/make_rust_source_archive.py", "make", rebuilt],
                           cwd=prior, env=dict(os.environ, RUSTUP_TOOLCHAIN=pin), check=True)
            archive = rebuilt / REGISTRY
            origin = "rebuilt from the pinned development funding source"
        require_digest(archive, CHECKSUM)
        (out / "prior").mkdir()
        shutil.copy2(archive, out / "prior" / REGISTRY)
    (out / "provenance.json").write_text(json.dumps(dict(purpose="development wallet rehearsal",
        prior=PRIOR, prior_archive_sha256=CHECKSUM, prior_archive_origin=origin,
        orchard_revision=revision, pins=PIN), indent=2) + "\n")


if __name__ == "__main__":
    main()
