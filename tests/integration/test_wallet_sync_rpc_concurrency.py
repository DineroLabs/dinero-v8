#!/usr/bin/env python3
"""Exercise the real wallet sync RPC handlers from concurrent connections."""

import base64
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def call(port, method):
    body = json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": []}).encode()
    request = urllib.request.Request(
        f"http://127.0.0.1:{port}/",
        data=body,
        headers={
            "content-type": "application/json",
            "authorization": "Basic " + base64.b64encode(b"rpc-test:rpc-test").decode(),
        },
    )
    for attempt in range(20):
        try:
            with urllib.request.urlopen(request, timeout=15) as response:
                reply = json.load(response)
            if reply.get("error") is not None:
                raise AssertionError(f"{method}: {reply['error']}")
            return reply.get("result")
        except urllib.error.HTTPError as error:
            if error.code != 429 or attempt == 19:
                raise
            time.sleep(0.25)


def main():
    daemon = sys.argv[1]
    with tempfile.TemporaryDirectory(prefix="dinero-sync-rpc-race-") as root:
        rpc_port = free_port()
        p2p_port = free_port()
        log_path = Path(root) / "daemon.log"
        with log_path.open("wb") as log:
            process = subprocess.Popen(
                [daemon, "-regtest", "-daemon=0", "-server", "-rpcuser=rpc-test",
                 "-rpcpassword=rpc-test", f"-rpcport={rpc_port}", f"-port={p2p_port}",
                 f"-datadir={root}", "-listenonion=0", "-discover=0", "-dnsseed=0",
                 "-fixedseeds=0"],
                stdout=log, stderr=subprocess.STDOUT,
            )
            try:
                for _ in range(90):
                    if process.poll() is not None:
                        raise AssertionError(f"daemon exited during startup: {process.returncode}")
                    try:
                        if call(rpc_port, "getblockcount") is not None:
                            break
                    except (OSError, TimeoutError):
                        pass
                    time.sleep(1)
                else:
                    raise AssertionError("daemon RPC did not become ready")

                methods = ("wallet.getsyncstatus", "wallet.getslowreason", "wallet.getreorginfo")

                def poll(worker):
                    for index in range(48):
                        method = methods[(worker + index) % len(methods)]
                        result = call(rpc_port, method)
                        if not isinstance(result, dict):
                            raise AssertionError(f"{method} returned {result!r}")
                        expected = {"wallet.getsyncstatus": "phase",
                                    "wallet.getslowreason": "all_reasons",
                                    "wallet.getreorginfo": "recent_reorgs"}[method]
                        if expected not in result:
                            raise AssertionError(f"{method} missing {expected}: {result!r}")
                        # The RPC server allows 50 requests/sec per IP. Keep
                        # concurrent calls under that production limit.
                        time.sleep(0.12)

                with ThreadPoolExecutor(max_workers=4) as pool:
                    list(pool.map(poll, range(4)))
                if process.poll() is not None:
                    raise AssertionError(f"daemon exited during concurrent RPCs: {process.returncode}")
                print("PASS 192 wallet sync diagnostic RPCs from four concurrent clients")
                return 0
            except Exception:
                print(f"daemon exit status at failure: {process.poll()}", file=sys.stderr)
                print(log_path.read_text(errors="replace")[-12000:], file=sys.stderr)
                raise
            finally:
                process.terminate()
                try:
                    process.wait(timeout=30)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=10)


if __name__ == "__main__":
    sys.exit(main())
