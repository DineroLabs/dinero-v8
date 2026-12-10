#!/usr/bin/env python3
"""A wallet name with non-English letters must reopen under that name.

Before this check the node stored a new wallet under its name with every
non-ASCII letter dropped ("Štednja" -> wallets/wallet_tednja.db, registry
row "tednja"), and then wrote a second registry row under the typed name,
pointing at a file that never existed. Opening the wallet by the name the
user chose failed after a restart, and the wallet list showed both names.

Plain regtest dinerod, offline. Checks:
  1. createhd "Štednja 貯金": the reply names the wallet as typed; after a
     restart the wallet list is exactly {default, Štednja 貯金} and the wallet
     opens with its address.
  2. createhd "My  Wallet!": the reply gives the stored name "My Wallet",
     no row is left under the typed name, and it reopens under "My Wallet".
  3. wallet.restore under "Обнова 表" (a public BIP39 test phrase) behaves
     like 1.
  4. A folder the old node left behind: a "tednja" wallet plus a "Štednja"
     row with no file. After a start, the orphan row is gone, "tednja" still
     opens, and the selection still points at a wallet that exists.

Usage: test_wallet_name_letters.py DINEROD
"""
import base64
import json
import os
from pathlib import Path
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time
import urllib.request

# BIP39 test vector (all-zero entropy). Public; used only on regtest.
TEST_MNEMONIC = " ".join(["abandon"] * 11 + ["about"])


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Node:
    def __init__(self, dinerod, datadir):
        self.dinerod, self.datadir = dinerod, datadir
        self.log = datadir.parent / (datadir.name + ".log")
        self.rpcport, self.port = free_port(), free_port()
        self.proc = None

    def start(self):
        self.proc = subprocess.Popen(
            [self.dinerod, "-regtest", "-daemon=0", "-server", f"-rpcport={self.rpcport}",
             f"-port={self.port}", f"-datadir={self.datadir}", "-listenonion=0",
             "-discover=0", "-dnsseed=0", "-fixedseeds=0"],
            stdout=open(self.log, "ab"), stderr=subprocess.STDOUT)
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

    def wallets(self):
        return {w.get("name") if isinstance(w, dict) else w for w in self.call("wallet.listwallets")}

    def address(self):
        a = self.call("wallet.getnewaddress")
        return a.get("address") if isinstance(a, dict) else a

    def addresses(self):
        return json.dumps(self.call("wallet.listaddresses"), ensure_ascii=False)


def no_secret(reply):
    return {k: v for k, v in (reply or {}).items() if k not in ("mnemonic", "seed")}


def expect(cond, what):
    if not cond:
        raise RuntimeError(what)


def check_created(dinerod, base, typed, stored, make):
    node = Node(dinerod, base / f"node-{len(list(base.iterdir()))}")
    node.datadir.mkdir()
    try:
        node.start()
        before = node.wallets()
        reply = make(node, typed)
        expect(isinstance(reply, dict) and reply.get("success") is not False and not reply.get("error"),
               f"creating {ascii(typed)} failed: {ascii(str(no_secret(reply)))}")
        expect(reply.get("wallet_name") == stored,
               f"reply names the wallet {ascii(reply.get('wallet_name'))}, expected {ascii(stored)}")
        node.call("wallet.open", {"name": stored})
        address = node.address()
        node.stop()
        node.start()
        after = node.wallets()
        expect(after == before | {stored},
               f"wallet list after restart is {ascii(sorted(after))}, expected {ascii(sorted(before | {stored}))}")
        node.call("wallet.open", {"name": stored})
        expect(address in node.addresses(), "the reopened wallet does not have its address")
    finally:
        node.stop()


def check_orphan_repair(dinerod, base):
    node = Node(dinerod, base / "node-orphan")
    node.datadir.mkdir()
    try:
        node.start()
        node.call("wallet.createhd", {"name": "tednja", "word_count": 12})
        node.call("wallet.open", {"name": "tednja"})
        address = node.address()
        node.stop()
        # What the old node left after createhd "Štednja": a row under the
        # typed name whose file never existed, selected as the active wallet.
        registry = sqlite3.connect(node.datadir / "wallet_registry.db")
        with registry:
            registry.execute(
                "INSERT INTO wallets (name, path, network, encrypted, created_at) VALUES (?, ?, 'mainnet', 0, 0)",
                ("Štednja", str(node.datadir / "wallets" / "wallet_Štednja.db")))
            orphan_id = registry.execute("SELECT id FROM wallets WHERE name = 'Štednja'").fetchone()[0]
            registry.execute("UPDATE wallet_selection SET wallet_id = ?", (orphan_id,))
            # Without a selection the node falls back to the most recently
            # opened wallet; make that a different one, so only moving the
            # selection to the real wallet passes.
            registry.execute("UPDATE wallets SET last_opened = 4102444800 WHERE name = 'default'")
        registry.close()
        node.start()
        # Read before any wallet.open, which would select a wallet itself.
        registry = sqlite3.connect(f"file:{node.datadir / 'wallet_registry.db'}?mode=ro", uri=True)
        selected = registry.execute(
            "SELECT w.name FROM wallet_selection s LEFT JOIN wallets w ON w.id = s.wallet_id").fetchall()
        registry.close()
        expect(selected == [("tednja",)],
               f"the wallet selection should have moved to the real wallet, found {ascii(selected)}")
        after = node.wallets()
        expect("Štednja" not in after, f"the orphan row is still listed: {ascii(sorted(after))}")
        expect("tednja" in after, f"the real wallet is missing: {ascii(sorted(after))}")
        node.call("wallet.open", {"name": "tednja"})
        expect(address in node.addresses(), "the real wallet lost its address")
    finally:
        node.stop()


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    dinerod = str(Path(sys.argv[1]).resolve(strict=True))
    base = Path(tempfile.mkdtemp(prefix="dinero-wallet-name-letters-"))
    createhd = lambda node, name: node.call("wallet.createhd", {"name": name, "word_count": 12})
    restore = lambda node, name: node.call("wallet.restore", {"name": name, "mnemonic": TEST_MNEMONIC})
    cases = [
        ("non-English name is kept", lambda: check_created(dinerod, base, "Štednja 貯金", "Štednja 貯金", createhd)),
        ("punctuation is dropped once, everywhere", lambda: check_created(dinerod, base, "My  Wallet!", "My Wallet", createhd)),
        ("restore keeps a non-English name", lambda: check_created(dinerod, base, "Обнова 表", "Обнова 表", restore)),
        ("an orphan row from the old node is removed", lambda: check_orphan_repair(dinerod, base)),
    ]
    failures = 0
    for label, run in cases:
        try:
            run()
            print(f"PASS {label}", flush=True)
        except Exception as e:
            failures += 1
            print(f"FAIL {label}: {ascii(str(e))}", flush=True)
    if failures:
        print(f"FAILED: {failures} of {len(cases)} wallet name checks", flush=True)
        return 1
    print(f"ALL {len(cases)} WALLET NAME CHECKS PASSED", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
