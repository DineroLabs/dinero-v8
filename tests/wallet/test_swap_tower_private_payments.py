#!/usr/bin/env python3
"""The watchtower program itself reads blocks that hold private payments.

It is built on its own, apart from the node, so tests of the sources say nothing
about it. Here the real program watches a swap on a stand-in for the node, whose
blocks hold one. There is no Bitcoin node: the tower must miss that one only.
"""
import base64
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time

if not __debug__:
    raise RuntimeError("assertions require unoptimized Python")

ROOT = Path(__file__).resolve().parents[2]
PAYMENT = (ROOT / "rust/orchard_backend/tests/fixtures/candidate-envelope.bin").read_bytes()
# A package with every signature the tower checks.
PACKAGE = re.search(r'kPackage = "(format=dinswap1t1[^"]*)"', (ROOT / "tests/wallet/test_swap_tower.cpp").read_text())[1]
TIP = 12
LOGIN = "test:test"


def block():
    """Header, one transaction, no Utreexo section."""
    return (bytes(128) + b"\x01" + PAYMENT + b"\x00").hex()


class Node(BaseHTTPRequestHandler):
    read = set()

    def do_POST(self):
        assert self.headers["Authorization"] == "Basic " + base64.b64encode(LOGIN.encode()).decode()
        call = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        method, params = call["method"], call["params"]
        if method == "getblockchaininfo":
            result = {"blocks": TIP, "mediantime": 1_800_000_000}
        elif method == "getblockhash":
            result = f"block-{params[0]}"
        elif method == "getblock":
            self.read.add(params[0])
            result = block()
        else:
            result = None
        body = json.dumps({"jsonrpc": "2.0", "id": call.get("id"), "error": None, "result": result}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_):
        pass


def main():
    tower = Path(sys.argv[1]).resolve(strict=True)
    node = ThreadingHTTPServer(("127.0.0.1", 0), Node)
    threading.Thread(target=node.serve_forever, daemon=True).start()
    nobody = socket.socket()  # Bound but not listening, so nothing else answers there.
    nobody.bind(("127.0.0.1", 0))
    with tempfile.TemporaryDirectory(prefix="dinero-tower-private-") as work:
        inbox = Path(work) / "inbox"
        inbox.mkdir(mode=0o700)
        (inbox / "swap.pkg").write_text(PACKAGE.encode().decode("unicode_escape"))
        log = Path(work) / "tower.log"
        with log.open("wb") as out:
            process = subprocess.Popen(
                [tower, "--inbox", inbox, "--din-rpc", f"127.0.0.1:{node.server_port}", "--din-auth", LOGIN,
                 "--btc-rpc", f"127.0.0.1:{nobody.getsockname()[1]}", "--btc-auth", LOGIN,
                 "--din-hrp", "rdin", "--btc-chain", "regtest", "--interval", "1"],
                stdin=subprocess.DEVNULL, stdout=out, stderr=out)
        try:
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline and "not observed" not in log.read_text(errors="replace"):
                assert process.poll() is None, log.read_text(errors="replace")
                time.sleep(0.1)
        finally:
            process.terminate()
            process.wait(30)
        said = log.read_text(errors="replace")
        assert "loaded swap.pkg" in said, said
        assert "the Bitcoin node is unreachable" in said and "neither node" not in said, said
        assert f"block-{TIP}" in Node.read, (sorted(Node.read), said)
    print(f"PASS the tower read {len(Node.read)} blocks with private payments up to the last one")


if __name__ == "__main__":
    main()
