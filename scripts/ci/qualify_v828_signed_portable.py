#!/usr/bin/env python3
"""Run the release wallet recovery checks on the preserved signed Windows zip."""

import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import zipfile


SOURCE = "4f1f85ead799bda987e006bcdaee0e570ac243bd"
PRODUCER_RUN = 47043588996
REVISION = "77cd515ba72819bf4804e9e4231311ec6a5fc26b"
HARNESSES = {
    "owned": (
        ".github/qualification/wallet_reorg_owned_replacement.py",
        "91d84c9bed99e6afd9dee720810400706aff83f7100547432bfc3ef12fa77856",
    ),
    "mid": (
        ".github/qualification/wallet_reorg_midtransition.py",
        "0b61911713f95dee77104e5df3d70b05fa3c9fe116c5fcff90bfda82d320a697",
    ),
}
ARTIFACT = (
    Path("signed-input")
    / "dinero-v8/dinero-v8/packaging/windows/dist"
    / "dinero-v8.2.8-windows-x86_64-msvc.zip"
)
PIN = "9da328fa39cc0192e1b1559c2343dc596ba16138b860e60cce54e54edb3a97ca"


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def require(ok: bool, message: str) -> None:
    if not ok:
        raise RuntimeError(message)


def main() -> None:
    require(ARTIFACT.is_file(), "Preserved portable archive missing")
    require(sha256(ARTIFACT.read_bytes()) == PIN, "Preserved portable archive hash differs")
    output = Path("qualified-windows")
    output.mkdir(exist_ok=True)
    extracted = Path(os.environ["RUNNER_TEMP"]) / "v828-signed-portable"
    with zipfile.ZipFile(ARTIFACT) as archive:
        require(archive.testzip() is None, "Portable archive CRC failed")
        require(len(archive.namelist()) == 14, "Portable archive inventory differs")
        for line in archive.read("SHA256SUMS.txt").decode("ascii").splitlines():
            pin, name = line.split("  ", 1)
            require(sha256(archive.read(name)) == pin, f"Portable inner digest differs: {name}")
        archive.extractall(extracted)
    for path in (extracted / "bin").iterdir():
        if path.suffix.lower() not in {".exe", ".dll"}:
            continue
        command = (
            "$s=Get-AuthenticodeSignature -LiteralPath '"
            + str(path).replace("'", "''")
            + "'; if ($s.Status -ne 'Valid') { throw 'Invalid portable signature' }"
        )
        subprocess.run(["powershell", "-NoProfile", "-Command", command], check=True)
    daemon = extracted / "bin/dinerod.exe"
    clean = dict(
        os.environ,
        PATH=os.environ["SystemRoot"] + "\\System32;" + os.environ["SystemRoot"],
        DINEROD=str(daemon),
    )
    version = subprocess.check_output([str(daemon), "--version"], env=clean, text=True)
    require(SOURCE in version, "Portable daemon source differs from signed release tag")
    subprocess.run(["git", "fetch", "--depth=1", "origin", REVISION], check=True)
    harness_paths = {}
    for key, (name, pin) in HARNESSES.items():
        data = subprocess.check_output(["git", "show", REVISION + ":" + name])
        require(sha256(data) == pin, f"Pinned wallet harness differs: {key}")
        path = Path(os.environ["RUNNER_TEMP"]) / Path(name).name
        path.write_bytes(data)
        harness_paths[key] = path
    for label, key, extra in (
        ("normal", "owned", []),
        ("pending-restart", "owned", ["--crash-pending-connect"]),
        ("midtransition", "mid", []),
    ):
        result = subprocess.run(
            [sys.executable, str(harness_paths[key]), *extra],
            env=clean,
            capture_output=True,
            timeout=360,
        )
        (output / f"portable-wallet-{label}.log").write_bytes(result.stdout + result.stderr)
        require(result.returncode == 0, f"Signed portable wallet regression failed: {label}")
        print(f"Signed portable wallet recovery passed: {label}")
    receipt = {
        "status": "PASS",
        "source_commit": SOURCE,
        "signed_producer_run": PRODUCER_RUN,
        "tooling_commit": os.environ["GITHUB_SHA"],
        "portable_sha256": PIN,
        "portable_inner_checksums": "PASS",
        "portable_signatures": "PASS",
        "wallet_cases": 3,
        "clean_PATH": True,
    }
    (output / "portable-wallet-result.json").write_text(json.dumps(receipt, indent=2) + "\n")


if __name__ == "__main__":
    main()
