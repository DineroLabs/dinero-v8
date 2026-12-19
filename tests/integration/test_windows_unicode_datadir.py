#!/usr/bin/env python3
"""A data folder whose path has non-English letters must work end to end.

New users get a data folder under their own profile folder, so a user
named "Jürgen Weiß", "Çağrı Işık", "Ćurić", "Иван" or "山田太郎" runs the
node from such a path on the first start. For each name this starts the
real dinerod with --datadir there (regtest, offline), creates a wallet the
way the desktop app does, gets an address, asks dinero-cli for the block
count with the same --datadir, stops the node, starts it again and checks
the same wallet and address come back.

Wrong-but-silent outcomes count as failures: every file must be inside the
expected folder, and no file or folder name may contain '?' or U+FFFD (what
a name turns into when the folder name was converted to the wrong
encoding).

Usage: test_windows_unicode_datadir.py DINEROD DINERO_CLI
Runs on any platform; it exists for Windows, where both the program
arguments and SQLite paths depend on the process code page.
"""
import base64
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

# One plain name as a control, then names in several scripts. On a
# US-English Windows (code page 1252) the first accented names are inside
# the code page and the rest are not; 表 ends in a backslash byte in the
# Japanese code page (932).
PROFILE_NAMES = [
    "Plain User",
    "Jürgen Weiß",
    "José Ćurić Đžš",
    "Çağrı Işık İğ",
    "Иван Петров",
    "山田太郎 表",
]
# The wallet name stays plain: this test is about the data folder. (A
# wallet name with non-English letters is a separate case: the wallet file
# name drops those letters, so it is not covered here.)
WALLET_NAME = "Savings 1"


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Node:
    def __init__(self, dinerod, datadir, env, log):
        self.dinerod, self.datadir, self.env, self.log = dinerod, datadir, env, log
        self.rpcport, self.port = free_port(), free_port()
        self.proc = None

    def start(self):
        self.proc = subprocess.Popen(
            [self.dinerod, "-regtest", "-daemon=0", "-server", f"-rpcport={self.rpcport}",
             f"-port={self.port}", f"-datadir={self.datadir}", "-listenonion=0",
             "-discover=0", "-dnsseed=0", "-fixedseeds=0"],
            env=self.env, stdout=open(self.log, "ab"), stderr=subprocess.STDOUT)
        deadline = time.time() + 120
        while time.time() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(f"dinerod exited with {self.proc.returncode} during start")
            try:
                if self.call("getblockcount") is not None:
                    return
            except (OSError, RuntimeError, ValueError):
                pass
            time.sleep(1)
        raise RuntimeError("dinerod RPC did not come up")

    def call(self, method, params=None, timeout=60):
        # The cookie is read through Python's own (wide) file APIs, so it is
        # found only if dinerod wrote it inside the expected folder.
        cookie = (self.datadir / ".cookie").read_text(encoding="utf-8").strip()
        body = json.dumps({"jsonrpc": "2.0", "id": 1, "method": method,
                           "params": params if params is not None else []}).encode()
        req = urllib.request.Request(f"http://127.0.0.1:{self.rpcport}/", data=body, headers={
            "content-type": "application/json",
            "authorization": "Basic " + base64.b64encode(cookie.encode()).decode()})
        reply = json.load(urllib.request.urlopen(req, timeout=timeout))
        if reply.get("error"):
            raise RuntimeError(f"{method}: {reply['error']}")
        return reply.get("result")

    def stop(self):
        if self.proc is None or self.proc.poll() is not None:
            return
        try:
            self.call("stop")
        except Exception:
            pass
        try:
            self.proc.wait(timeout=120)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=30)
            raise RuntimeError("dinerod did not stop after the stop request")


def wallet_names(node):
    listed = node.call("wallet.listwallets")
    return {w.get("name") if isinstance(w, dict) else w for w in listed}


def addresses_of(node):
    found = node.call("wallet.listaddresses")
    return json.dumps(found, ensure_ascii=False)


def mangled_names(root):
    bad = []
    for dirpath, dirnames, filenames in os.walk(root):
        for name in dirnames + filenames:
            if "?" in name or "�" in name:
                bad.append(os.path.join(dirpath, name))
    return bad


def check_profile(dinerod, cli, base, index, profile):
    case = base / f"case{index}"
    profile_dir = case / profile
    appdata = profile_dir / "AppData" / "Roaming"
    datadir = appdata / "Dinero"
    datadir.mkdir(parents=True)
    env = dict(os.environ, APPDATA=str(appdata), USERPROFILE=str(profile_dir),
               HOME=str(profile_dir))
    log = case / "dinerod.log"
    node = Node(dinerod, datadir, env, log)
    try:
        node.start()
        created = node.call("wallet.createhd", {"name": WALLET_NAME, "word_count": 12})
        if not isinstance(created, dict) or created.get("success") is False or created.get("error"):
            raise RuntimeError("wallet.createhd did not succeed: "
                               + str({k: v for k, v in (created or {}).items() if k != "mnemonic"}))
        address = node.call("wallet.getnewaddress")
        address = address.get("address") if isinstance(address, dict) else address
        if not address:
            raise RuntimeError("no address from wallet.getnewaddress")

        # dinero-cli gets the same folder on its command line and must find
        # the node's cookie there.
        completed = subprocess.run(
            [cli, "-regtest", f"-rpcport={node.rpcport}", f"-datadir={datadir}", "getblockcount"],
            env=env, capture_output=True, timeout=60)
        if completed.returncode != 0 or completed.stdout.strip() != b"0":
            raise RuntimeError(f"dinero-cli getblockcount failed (exit {completed.returncode}): "
                               f"{completed.stdout[-300:]!r} {completed.stderr[-300:]!r}")

        node.stop()
        node.start()
        if WALLET_NAME not in wallet_names(node):
            node.call("wallet.open", {"name": WALLET_NAME})
        if WALLET_NAME not in wallet_names(node):
            raise RuntimeError("the wallet is not listed after a restart")
        node.call("wallet.open", {"name": WALLET_NAME})
        if address not in addresses_of(node):
            raise RuntimeError("the wallet reopened after a restart does not have its address")
        node.stop()
    finally:
        node.stop()

    outside = sorted(p.name for p in case.iterdir()) != sorted([profile, "dinerod.log"])
    if outside:
        raise RuntimeError(f"files were created outside the data folder: {sorted(ascii(p.name) for p in case.iterdir())}")
    bad = mangled_names(case)
    if bad:
        raise RuntimeError(f"mangled names on disk: {[ascii(b) for b in bad[:10]]}")
    if not (datadir / "wallet_registry.db").is_file():
        raise RuntimeError("wallet_registry.db is not in the data folder")
    if not any((datadir / "wallets").glob("wallet_*.db")):
        raise RuntimeError("no wallet database in the data folder")


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    dinerod, cli = (str(Path(a).resolve(strict=True)) for a in sys.argv[1:])
    base = Path(tempfile.mkdtemp(prefix="dinero-unicode-datadir-"))
    failures = 0
    for index, profile in enumerate(PROFILE_NAMES):
        # ascii() keeps the report readable on a console that cannot print
        # these letters.
        try:
            check_profile(dinerod, cli, base, index, profile)
            print(f"PASS unicode data folder {ascii(profile)}", flush=True)
        except Exception as e:
            failures += 1
            print(f"FAIL unicode data folder {ascii(profile)}: {ascii(str(e))}", flush=True)
            log = base / f"case{index}" / "dinerod.log"
            if log.exists():
                tail = log.read_bytes()[-1500:].decode("utf-8", "replace")
                print("  dinerod log tail: " + ascii(tail), flush=True)
    if failures:
        print(f"FAILED: {failures} of {len(PROFILE_NAMES)} data folders", flush=True)
        return 1
    print(f"ALL {len(PROFILE_NAMES)} UNICODE DATA FOLDERS PASSED", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
