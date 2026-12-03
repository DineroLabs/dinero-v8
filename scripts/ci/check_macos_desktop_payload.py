#!/usr/bin/env python3
"""Check Mac product tools at their actual app/DMG install locations."""
import argparse
import hashlib
import json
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
RECEIPT_NAME = 'miner-build-receipts.json'


def sha256(path):
    digest = hashlib.sha256()
    with path.open('rb') as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b''):
            digest.update(chunk)
    return digest.hexdigest()


def miner_sources(build_dir, sv2_dir):
    roots = {'core': build_dir, 'sv2': sv2_dir}
    for name, (origin, relative) in MINER_SOURCES.items():
        source = roots[origin] / relative
        if not source.is_file():
            raise ValueError(f'missing qualified miner build output: {source}')
        yield name, origin, source


def record_pre_sign(app_bundle, build_dir, sv2_dir):
    """Record exact miner copies before macdeployqt and codesign alter Mach-O files."""
    contents = app_bundle / 'Contents'
    miners = {}
    for name, origin, source in miner_sources(build_dir, sv2_dir):
        expected = sha256(source)
        for folder in ('MacOS', 'Resources'):
            bundled = contents / folder / name
            if not bundled.is_file() or sha256(bundled) != expected:
                raise ValueError(f'{bundled}: pre-sign miner differs from {source}')
        miners[name] = {'origin': origin, 'sha256': expected}
    receipt = contents / 'Resources' / RECEIPT_NAME
    receipt.write_text(json.dumps({'schema': 1, 'miners': miners}, sort_keys=True) + '\n')
    print(f'PASS: recorded {len(miners)} pre-sign miner build receipts')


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

    app = stage / 'dinero-qt.app/Contents'
    built_app = build_dir / 'bin/dinero-qt.app/Contents'
    receipt = app / 'Resources' / RECEIPT_NAME
    built_receipt = built_app / 'Resources' / RECEIPT_NAME
    if not receipt.is_file() or not built_receipt.is_file() or sha256(receipt) != sha256(built_receipt):
        raise ValueError('staged miner build receipt differs from qualified app')
    data = json.loads(receipt.read_text())
    if data.get('schema') != 1 or set(data.get('miners', {})) != set(MINER_SOURCES):
        raise ValueError('invalid miner build receipt')
    for name, origin, source in miner_sources(build_dir, sv2_dir):
        expected = sha256(source)
        if data['miners'][name] != {'origin': origin, 'sha256': expected}:
            raise ValueError(f'{name}: pre-sign miner build receipt differs from {source}')
        for folder in ('MacOS', 'Resources'):
            installed = app / folder / name
            qualified = built_app / folder / name
            if not installed.is_file() or not qualified.is_file() or not os.access(installed, os.X_OK):
                raise ValueError(f'missing bundled miner: {installed}')
            actual = subprocess.check_output(['lipo', '-archs', str(installed)], text=True).strip()
            if actual != arch:
                raise ValueError(f'{installed}: expected native {arch}, got {actual}')
            if sha256(installed) != sha256(qualified):
                raise ValueError(f'{installed}: sha256 mismatch against qualified app')
        print(f'miner_receipt {name} source={origin} sha256={expected}')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('stage', type=pathlib.Path)
    p.add_argument('--arch', choices=['arm64', 'x86_64'])
    p.add_argument('--build-dir', type=pathlib.Path)
    p.add_argument('--sv2-dir', type=pathlib.Path)
    p.add_argument('--record-pre-sign', action='store_true')
    args = p.parse_args()
    try:
        if args.record_pre_sign:
            if args.build_dir is None or args.sv2_dir is None:
                raise ValueError('pre-sign miner receipts require both build directories')
            record_pre_sign(args.stage, args.build_dir, args.sv2_dir)
        else:
            if args.arch is None:
                raise ValueError('--arch is required for staged app checks')
            check(args.stage, args.arch, args.build_dir, args.sv2_dir)
    except (ValueError, OSError, json.JSONDecodeError, subprocess.CalledProcessError) as exc:
        p.exit(1, f'{exc}\n')
