#!/usr/bin/env python3
"""Check Mac product tools at their actual app/DMG install locations."""
import argparse
import hashlib
import os
import pathlib
import subprocess

APP_TOOLS = ('dinerod', 'dinero-cli', 'dinero-swap-tower', 'dinero-qt',
             'dinero-miner', 'dinero-solo-miner', 'dinero-gpu-miner',
             'dinero-stratum-worker', 'dinero-sv2-miner', 'dinero-sv2-gpu-miner',
             'dinero-seeder')
MINER_SOURCES = {
    'dinero-miner': ('core', 'dinero-miner'),
    'dinero-solo-miner': ('core', 'miner/dinero-solo-miner'),
    'dinero-gpu-miner': ('core', 'dinero-gpu-miner'),
    'dinero-sv2-miner': ('sv2', 'dinero-sv2-miner'),
    'dinero-sv2-gpu-miner': ('sv2', 'dinero-sv2-gpu-miner'),
}


def sha256(path):
    digest = hashlib.sha256()
    with path.open('rb') as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b''):
            digest.update(chunk)
    return digest.hexdigest()


def check(stage, arch, build_dir=None, sv2_dir=None):
    paths = [stage / 'dinero-qt.app/Contents/MacOS' / tool for tool in APP_TOOLS]
    # Wallet CLI is an operator sidecar; Qt does not launch it from the app.
    paths.append(stage / 'dinero-wallet-cli')
    for path in paths:
        if not path.is_file() or not os.access(path, os.X_OK):
            raise ValueError(f'missing executable product tool: {path}')
        actual = subprocess.check_output(['lipo', '-archs', str(path)], text=True).strip()
        if actual != arch:
            raise ValueError(f'{path}: expected native {arch}, got {actual}')
    print(f'PASS: all {len(paths)} product tools present and native {arch}')
    if (build_dir is None) != (sv2_dir is None):
        raise ValueError('both --build-dir and --sv2-dir are required for miner receipts')
    if build_dir is None:
        return

    roots = {'core': build_dir, 'sv2': sv2_dir}
    app = stage / 'dinero-qt.app/Contents'
    for name, (origin, relative) in MINER_SOURCES.items():
        source = roots[origin] / relative
        if not source.is_file():
            raise ValueError(f'missing qualified miner build output: {source}')
        expected = sha256(source)
        for folder in ('MacOS', 'Resources'):
            installed = app / folder / name
            if not installed.is_file():
                raise ValueError(f'missing bundled miner: {installed}')
            actual = sha256(installed)
            if actual != expected:
                raise ValueError(f'{installed}: sha256 mismatch against {source}')
        print(f'miner_receipt {name} source={origin} sha256={expected}')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('stage', type=pathlib.Path)
    p.add_argument('--arch', choices=['arm64', 'x86_64'], required=True)
    p.add_argument('--build-dir', type=pathlib.Path)
    p.add_argument('--sv2-dir', type=pathlib.Path)
    args = p.parse_args()
    try:
        check(args.stage, args.arch, args.build_dir, args.sv2_dir)
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        p.exit(1, f'{exc}\n')
