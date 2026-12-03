#!/usr/bin/env python3
"""Compare every Windows GUI miner with its qualified source or signed stage."""

import argparse
import hashlib
from pathlib import Path


MINER_SOURCES = {
    "dinero-miner.exe": ("core", "Release/dinero-miner.exe"),
    "dinero-solo-miner.exe": ("core", "miner/Release/dinero-solo-miner.exe"),
    "dinero-gpu-miner.exe": ("core", "Release/dinero-gpu-miner.exe"),
    "dinero-sv2-miner.exe": ("sv2", "dinero-sv2-miner.exe"),
    "dinero-sv2-gpu-miner.exe": ("sv2", "dinero-sv2-gpu-miner.exe"),
}


def sha256(path):
    if path.is_symlink() or not path.is_file():
        raise ValueError(f"missing ordinary miner binary: {path}")
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def check(stage, build_dir=None, sv2_dir=None, installed_dir=None):
    if (build_dir is None) != (sv2_dir is None):
        raise ValueError("both --build-dir and --sv2-dir are required")
    if build_dir is None and installed_dir is None:
        raise ValueError("provide build outputs or an installed directory")
    roots = {"core": build_dir, "sv2": sv2_dir}
    for name, (origin, relative) in MINER_SOURCES.items():
        staged = stage / name
        stage_hash = sha256(staged)
        if build_dir is not None:
            source = roots[origin] / relative
            if sha256(source) != stage_hash:
                raise ValueError(f"{staged}: differs from qualified build output {source}")
        if installed_dir is not None:
            installed = installed_dir / name
            if sha256(installed) != stage_hash:
                raise ValueError(f"{installed}: differs from signed installer stage {staged}")
        print(f"miner_receipt {name} sha256={stage_hash}")


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--stage", type=Path, required=True)
    p.add_argument("--build-dir", type=Path)
    p.add_argument("--sv2-dir", type=Path)
    p.add_argument("--installed-dir", type=Path)
    args = p.parse_args()
    try:
        check(args.stage, args.build_dir, args.sv2_dir, args.installed_dir)
    except (ValueError, OSError) as exc:
        p.exit(1, f"{exc}\n")
