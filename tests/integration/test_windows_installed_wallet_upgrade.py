#!/usr/bin/env python3
"""Local v8.2.8 -> v8.2.10 -> v8.2.8 installer rehearsal, disposable Windows VM only.

This uses actual installers, changes the machine's application registration,
and leaves the rollback installed. Windows may ask for elevation for each
installer. Use --interactive to observe the signed candidate setup. Windows
may need network access for certificate validation. The Qt startup helper
exercises the app's folder selection with a private settings file. Check
the actual installed app separately in a disposable profile.
"""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

OLD_SHA256 = "81a2095e4ec8eb584be0889abbbd8c466d0c8655c0c174655d048bbd81c22d8e"
# Extracted directly from the verified release setup. Compare the delivered
# programs before launching them, including after the rollback.
OLD_PROGRAMS = {
    "dinero-cli.exe": "7f3f3aafc879130c7cfe0c51955fd148224a88ca9424e6c936025c7b755d3145",
    "dinero-qt.exe": "4d76bcf0a1351bc31bb99e4aa3339dded98aef43d103fa9f1dcbae25af5b83e6",
    "dinerod.exe": "0b530a903075e61c6771406099514bf3575f7e61c2fa26574b8ab2b53253360b",
}


def require(test, message):
    if not test:
        raise RuntimeError(message)


def sha(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def powershell(command, **values):
    exe = Path(os.environ["SystemRoot"]) / "System32/WindowsPowerShell/v1.0/powershell.exe"
    subprocess.run([exe, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command",
                    "$ErrorActionPreference='Stop'; " + command],
                   env={**os.environ, **values}, check=True, timeout=1200)


def registered(view):
    import winreg
    try:
        key = winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\Dinero",
                             0, winreg.KEY_READ | view)
    except FileNotFoundError:
        return None
    with key:
        return (Path(winreg.QueryValueEx(key, "InstallDir")[0]),
                winreg.QueryValueEx(key, "Version")[0])


def install(setup, expected_hash, version, target, expected_files, *, choose_path, interactive=False):
    import winreg
    require(sha(setup) == expected_hash, "unexpected installer SHA-256")
    if interactive:
        require(not choose_path and version == "8.2.10", "only the candidate can run interactively")
        require(registered(winreg.KEY_WOW64_64KEY) == (target, "8.2.8"), "missing baseline installation")
    # v8.2.8 stops running Dinero processes by name. Do not let it interrupt
    # an unrelated app. The VM and installed program directory are disposable.
    powershell("""
    if (Get-Process -Name 'dinero-*','dinerod' -ErrorAction SilentlyContinue) {
        throw 'Close Dinero and all miners before testing'
    }
    if ($env:QA_ARGUMENTS) {
        $p = Start-Process -FilePath $env:QA_INSTALLER -ArgumentList $env:QA_ARGUMENTS -Wait -PassThru
    } else {
        $signature = Get-AuthenticodeSignature -LiteralPath $env:QA_INSTALLER
        if ($signature.Status -ne 'Valid' -or !$signature.TimeStamperCertificate -or
            $signature.SignerCertificate.GetNameInfo('SimpleName', $false) -ne 'Mirsad Hajdarevic') {
            throw 'Expected a trusted, timestamped Dinero setup signature'
        }
        Write-Host 'Opening signed setup without any installer arguments'
        $p = Start-Process -FilePath $env:QA_INSTALLER -Wait -PassThru
    }
    Write-Host "Setup exited with code $($p.ExitCode)"
    if ($p.ExitCode -ne 0) {throw "Installer failed with exit $($p.ExitCode)"}
    """, QA_INSTALLER=str(setup), QA_ARGUMENTS="" if interactive else "/S" + (f" /D={target}" if choose_path else ""))
    require(registered(winreg.KEY_WOW64_64KEY) == (target, version),
            f"installer did not register the expected directory for {version}")
    require((target / "Uninstall.exe").is_file(), "uninstaller missing")
    for name, digest in expected_files.items():
        require(sha(target / name) == digest, f"installed {name} does not match {version} payload")
    output = subprocess.check_output([target / "dinerod.exe", "--version"], timeout=60)
    require(f"dinerod {version}".encode() in output.splitlines(), "installed daemon version")
    qt = subprocess.check_output([target / "dinero-qt.exe", "--version"], timeout=60)
    require(f"release_tag: {version}".encode() in qt.splitlines(), "installed Qt version")
    print(f"PASS installed {version} at {target}, setup SHA-256 {expected_hash}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--disposable-vm", required=True, action="store_true")
    parser.add_argument("--interactive", action="store_true",
                        help="open the signed candidate setup with no arguments and check every staged file")
    parser.add_argument("--previous", required=True, type=Path, help="official v8.2.8 setup")
    parser.add_argument("--setup", required=True, type=Path, help="v8.2.10 setup")
    parser.add_argument("--sha256", required=True, help="expected v8.2.10 setup digest")
    parser.add_argument("--stage", required=True, type=Path, help="v8.2.10 installer-stage")
    parser.add_argument("--desktop", required=True, type=Path, help="test_wallet_startup.exe")
    parser.add_argument("--cycle", required=True, type=Path, help="test_orchard_wallet_cycle_daemon.exe")
    parser.add_argument("--fixture", required=True, type=Path, help="test_legacy_snapshot_fixture.exe")
    args = parser.parse_args()
    require(sys.platform == "win32", "Windows only")
    import winreg
    from test_desktop_wallet_funded_upgrade import main as funded
    require(re.fullmatch(r"[0-9a-f]{64}", args.sha256.lower()), "bad candidate digest")
    setup, previous, desktop, cycle, fixture = (
        p.resolve(strict=True) for p in (args.setup, args.previous, args.desktop, args.cycle, args.fixture))
    require(sha(previous) == OLD_SHA256 and sha(setup) == args.sha256.lower(), "installer checksum mismatch")
    expected = {name: sha(args.stage / name) for name in OLD_PROGRAMS}
    require(expected != OLD_PROGRAMS, "candidate payload is the baseline")
    require(not any(args.stage.rglob("test_*.exe")), "test helper in installer payload")
    if args.interactive:
        expected = {p.relative_to(args.stage).as_posix(): sha(p) for p in args.stage.rglob("*") if p.is_file()}
        require("opengl32sw.dll" in expected and "platforms/qwindows.dll" in expected, "incomplete Qt runtime")
    for view in (winreg.KEY_WOW64_64KEY, winreg.KEY_WOW64_32KEY):
        require(registered(view) is None, "use a clean VM without an existing Dinero installation")
    programs = Path(os.environ.get("ProgramW6432") or os.environ["ProgramFiles"])
    target = programs / "Dinero upgrade test 828"
    require(not target.exists() and not (programs / "Dinero").exists(), "program folder in use")
    require(not (Path(os.environ["APPDATA"]) / "Dinero").exists(), "use a clean Windows profile")
    require(shutil.disk_usage(tempfile.gettempdir()).free > 40 << 30, "need 40 GiB of free test space")
    with tempfile.TemporaryDirectory(prefix="Dinero installer QA ") as tmp:
        root = Path(tmp)
        require(root.drive and not root.drive.startswith("\\"), "use a local NTFS test folder")
        installed = target / "dinerod.exe"
        os.environ["APPDATA"] = str(root)
        install(previous, OLD_SHA256, "8.2.8", target, OLD_PROGRAMS, choose_path=True)

        # Standalone helpers can resolve the installed runtime DLLs.
        os.environ["PATH"] = str(target) + os.pathsep + os.environ["PATH"]

        def upgrade():
            install(setup, args.sha256.lower(), "8.2.10", target, expected, choose_path=False,
                    interactive=args.interactive)
            subprocess.run([sys.executable, "-B", "-O", Path(__file__).with_name("test_desktop_wallet_upgrade.py"),
                            installed, fixture, desktop], check=True, timeout=900)

        def rollback():
            install(previous, OLD_SHA256, "8.2.8", target, OLD_PROGRAMS, choose_path=True)

        funded(root, installed, installed, desktop, cycle, fixture, upgrade=upgrade, rollback=rollback)
    print("PASS installed Windows wallet upgrade and rollback")


if __name__ == "__main__":
    main()
