#!/usr/bin/env python3
"""The wallet, forest and snapshot commands write only where a request may write.

A regtest node with its own folder: ordinary use works, and none of the
commands touches a hidden place, a link or a file that already exists.
Usage: test_rpc_file_paths.py DINEROD
"""
import base64
import http.client
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time

MNEMONIC = "abandon " * 11 + "about"  # the public BIP39 test vector
LABEL = "groceries\nsecond line\r\nthird line"


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def free_ports(count):
    holders = [socket.socket() for _ in range(count)]
    for holder in holders:
        holder.bind(("127.0.0.1", 0))
    ports = [holder.getsockname()[1] for holder in holders]
    for holder in holders:
        holder.close()
    return ports


class Node:
    def __init__(self, binary):
        self.root = Path(tempfile.mkdtemp(prefix="dinero-rpc-paths-")).resolve()
        self.datadir = self.root / ".node"  # hidden, like the default folder
        self.datadir.mkdir()
        self.rpc_port, p2p, wallet = free_ports(3)
        self.log = open(self.root / "daemon.log", "wb")
        self.process = subprocess.Popen(
            [binary, "--regtest", f"--datadir={self.datadir}", f"--rpcport={self.rpc_port}",
             f"--port={p2p}", f"--wallet-socket-port={wallet}", "--listen=0", "--dnsseed=0",
             "--fixedseeds=0", "--discover=0"],
            stdin=subprocess.DEVNULL, stdout=self.log, stderr=self.log,
            env={**os.environ, "HOME": str(self.root)})

    def call(self, method, params):
        cookie = (self.datadir / ".cookie").read_text().strip()
        conn = http.client.HTTPConnection("127.0.0.1", self.rpc_port, timeout=60)
        try:
            conn.request("POST", "/", json.dumps({"id": 1, "method": method, "params": params}), {
                "Content-Type": "application/json",
                "Authorization": "Basic " + base64.b64encode(cookie.encode()).decode()})
            return json.loads(conn.getresponse().read())
        finally:
            conn.close()

    def wait_ready(self):
        deadline = time.monotonic() + 90
        while time.monotonic() < deadline:
            require(self.process.poll() is None, "the node stopped during startup")
            try:
                if self.call("getblockcount", []).get("result") is not None:
                    return
            except (OSError, ValueError, http.client.HTTPException):
                pass
            time.sleep(0.3)
        raise RuntimeError("the node did not become ready")

    def stop(self):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(60)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        self.log.close()


def error_of(reply):
    """The error text of either reply shape, or None."""
    error = reply.get("error")
    if not error and isinstance(reply.get("result"), dict):
        error = reply["result"].get("error")
    if not error:
        return None
    return error.get("message", str(error)) if isinstance(error, dict) else str(error)


def main():
    require(len(sys.argv) == 2, __doc__)
    node = Node(sys.argv[1])
    print(f"Private isolated evidence: {node.root}", flush=True)
    passed = False
    try:
        node.wait_ready()

        def ok(method, params):
            reply = node.call(method, params)
            require(error_of(reply) is None, f"{method} {params} failed: {reply}")
            return reply["result"]

        ok("wallet.restore", {"name": "paths", "mnemonic": MNEMONIC, "rescan": False})
        address = ok("wallet.getnewaddress", [])
        address = address["address"] if isinstance(address, dict) else address
        ok("wallet.setlabel", [address, LABEL])
        ok("generatetoaddress", [3, address])

        writers = {"wallet.dumpwallet": ".txt", "wallet.backup": ".txt",
                   "utreexo.dumpforestinternal": ".forest", "blockchain.dumptxoutset": ".dat"}
        plain = node.root / "plain"
        hidden = node.root / ".hidden"
        inside = node.datadir / ".hidden"
        for folder in (plain, hidden, inside):
            folder.mkdir()
        (plain / "folder").symlink_to(hidden)
        for method, ending in writers.items():
            name = method + ending
            for target in (plain / name, node.datadir / name):
                ok(method, [str(target)])
                require(target.stat().st_size > 0, f"{method} wrote nothing to {target}")
            kept = (plain / name).read_bytes()
            (plain / ("dangling-" + name)).symlink_to(plain / ("nowhere-" + name))
            refused = {
                "an existing file": plain / name,
                "a hidden folder": hidden / name,
                "a hidden folder below the data directory": inside / name,
                "a hidden file": plain / ".profile",
                "a way round through ..": plain / ".." / ".hidden" / name,
                "a link to a hidden folder": plain / "folder" / name,
                "a link that leads nowhere": plain / ("dangling-" + name),
            }
            for what, target in refused.items():
                require(error_of(node.call(method, [str(target)])) is not None, f"{method} accepted {what}")
            require((plain / name).read_bytes() == kept, f"{method} changed an existing file")
            require(not list(hidden.iterdir()) and not list(inside.iterdir()), f"{method} wrote to a hidden folder")
            require(not (plain / ".profile").exists() and not (plain / ("nowhere-" + name)).exists(),
                    f"{method} wrote a refused file")
            print(f"PASS {method}", flush=True)
        # The publisher tools use a hidden temporary .dat name.
        ok("blockchain.dumptxoutset", [str(node.datadir / ".boundary.dat")])

        dump = (plain / "wallet.dumpwallet.txt").read_text()
        lines = [line for line in dump.splitlines() if "groceries" in line]
        require(len(lines) == 1 and "third line" in lines[0] and address in lines[0],
                "a label does not stay on the line of its address")
        print("PASS a label stays on its line", flush=True)

        if os.name == "posix":
            for name in ("wallet.dumpwallet.txt", "wallet.backup.txt"):
                require((plain / name).stat().st_mode & 0o077 == 0, f"{name} can be read by other accounts")
            print("PASS key files belong to their owner only", flush=True)

        # The CSV export may renew an earlier CSV export and nothing else.
        ok("wallet.recordsend", {"txid": "aa\nbb", "address": LABEL, "amount": 1.5})
        table = plain / "history.csv"
        for _ in range(2):
            ok("wallet.exportcsv", [str(table)])
        rows = table.read_text().splitlines()
        require(len(rows) > 1 and all(row.count(",") >= 6 for row in rows), f"broken CSV rows: {rows}")
        require(any("groceries" in row and "third line" in row and "aa bb" in row for row in rows),
                f"a recorded payment does not stay in its row: {rows}")
        settings = plain / "settings.txt"
        settings.write_text("listen=0\n")
        (plain / "link.csv").symlink_to(table)
        for target in (settings, hidden / "history.csv", inside / "history.csv", plain / "folder" / "history.csv",
                       plain / "link.csv"):
            require(error_of(node.call("wallet.exportcsv", [str(target)])) is not None,
                    f"wallet.exportcsv accepted {target}")
        require(settings.read_text() == "listen=0\n", "wallet.exportcsv changed another file")
        require((plain / "link.csv").is_symlink(), "wallet.exportcsv replaced a link")
        require(not list(hidden.iterdir()) and not list(inside.iterdir()), "wallet.exportcsv wrote to a hidden folder")
        print("PASS wallet.exportcsv", flush=True)

        copy = hidden / "dump.txt"
        shutil.copyfile(plain / "wallet.dumpwallet.txt", copy)
        (plain / "link.txt").symlink_to(plain / "wallet.dumpwallet.txt")
        for source in (copy, plain / "link.txt", plain / "missing.txt"):
            reply = node.call("wallet.importwallet", [str(source)])
            require("keys_imported" not in (reply.get("result") or {}), f"wallet.importwallet read {source}: {reply}")
        reply = node.call("wallet.importwallet", [str(plain / "wallet.dumpwallet.txt")])
        require("keys_imported" in (reply.get("result") or {}), f"an ordinary dump could not be read: {reply}")
        print("PASS wallet.importwallet", flush=True)
        passed = True
    finally:
        node.stop()
        if passed:
            shutil.rmtree(node.root, ignore_errors=True)
        else:
            print((node.root / "daemon.log").read_text(errors="replace")[-3000:], file=sys.stderr)


if __name__ == "__main__":
    main()
