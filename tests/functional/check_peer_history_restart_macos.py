#!/usr/bin/env python3
"""Exercise two cold starts with only local RPC and synthetic peer history on macOS.

Run python3 tests/functional/check_peer_history_restart_macos.py BUILD_DIR
Add --daemon PATH to check a bundled daemon with the build directory's CLI.
"""

import argparse
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time


PROFILE = """(version 1)
(allow default)
(deny network*)
(allow network* (local ip "localhost:*"))
(deny network-outbound (remote ip "*:20999"))"""
PEER = "203.0.113.131"
IDENTITY = "1" * 40


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def run_once(home, daemon, cli, rpc_port, wallet_port, discovered_towers):
    def rpc(method):
        result = subprocess.run(
            [cli, f"-datadir={home}", "-rpchost=127.0.0.1",
             f"-rpcport={rpc_port}", "-rpcclienttimeout=4", method],
            cwd=home, capture_output=True, timeout=8, text=True,
        )
        if result.returncode or method == "stop":
            return None
        return json.loads(result.stdout)

    options = []
    if discovered_towers:
        # Same arguments as the wallet. Resolve towers lazily, without
        # contacting anyone or accepting the default DNS service.
        approval = f"p2p:{'1' * 40}:{'a' * 64},{'2' * 40}:{'b' * 64}"
        options = ["--swap.enable=1", "--swap.mainnet_beta=1", "--swap.btc_backend=light",
                   "--swap.btc_servers=http://127.0.0.1:1,http://127.0.0.1:2", "--swap.btc_peers=none",
                   f"--swap.tower_url={approval}"]
    with (home / "node.log").open("w") as log:
        node = subprocess.Popen(
            ["/usr/bin/sandbox-exec", "-p", PROFILE, daemon, f"--datadir={home}",
             f"--wallet-socket-port={wallet_port}", *options],
            cwd=home, env=dict(os.environ, HOME=str(home)), stdout=log, stderr=log,
        )
    try:
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            check(node.poll() is None, "Isolated daemon exited during startup")
            if (home / ".cookie").exists() and rpc("getblockcount") is not None:
                break
            time.sleep(0.5)
        else:
            raise TimeoutError("Local RPC failed to start")
        check(rpc("getpeerinfo") == [], "Unexpected peer connection")
        if discovered_towers:
            check(rpc("swap.list") is not None, "Swaps refused P2P approvals")
            check(f"tower_url={approval}" in (home / "node.log").read_text(),
                  "Daemon did not select both P2P towers")
        check(rpc("services.list") == [], "Unverified service appeared without a peer")
        directory = home / "p2p-services-v1.json"
        for _ in range(50):
            if directory.exists():
                break
            time.sleep(0.1)
        check(directory.is_file(), "Missing P2P service snapshot")
        check(json.loads(directory.read_text()) == {"version": 1, "network": "mainnet", "services": []},
              "Unexpected public listing or wrong network")
        check(directory.stat().st_mode & 0o077 == 0, "Service file must be owner-only")
        stats = rpc("addrman.stats")
        check(stats and stats.get("tried_addresses") == 1, "Tried contact was not restored")
        rpc("stop")
        check(node.wait(30) == 0, "Unclean daemon shutdown")
    finally:
        if node.poll() is None:
            node.terminate()
            try:
                node.wait(10)
            except subprocess.TimeoutExpired:
                node.kill()
                node.wait()

    history = home / "peers.dat.history"
    records = [line.split() for line in history.read_text().splitlines()
               if line.startswith(f"{PEER}:20999 ")]
    check(len(records) == 1, "Missing or duplicated history")
    check(records[0][2] == "6" and records[0][4:6] == [IDENTITY, "42"],
          "History lost connection or proof observations")
    check(history.stat().st_mode & 0o077 == 0, "History file must be owner-only")
    check(IDENTITY not in (home / "peers.dat").read_text(), "Identity leaked into contact list")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_dir", type=Path)
    parser.add_argument("--daemon", type=Path)
    parser.add_argument("--discovered-towers", action="store_true", help="Also check a DINERO_SWAP_LIGHT_BTC build")
    args = parser.parse_args()
    build = args.build_dir.resolve()
    daemon = args.daemon.resolve() if args.daemon else build / "dinerod"
    with tempfile.TemporaryDirectory(prefix="dinero-peer-check-") as directory:
        home = Path(directory)
        with socket.socket() as rpc, socket.socket() as wallet:
            for sock in (rpc, wallet):
                sock.bind(("127.0.0.1", 0))
            rpc_port, wallet_port = rpc.getsockname()[1], wallet.getsockname()[1]
        (home / "dinero.conf").write_text(
            f"archival=1\nlisten=0\nport=20999\nrpcbind=127.0.0.1\nrpcport={rpc_port}\n"
            "portmap=0\nupnp=0\nnatpmp=0\nquic=0\ngen=0\np2p.stun.enabled=0\n"
            f"p2p.pool_key={'a' * 64}\np2p.pool_fee_bps=100\np2p.tower_key={'b' * 64}\n"
            "p2p.dnsseed=0\nwallet.socket.enable=0\nlightning.oracles.enable=0\n"
        )
        now = int(time.time())
        (home / "peers.dat").write_text(f"# DINERO_PEERS_V1\n{PEER} 20999 {now}\n")
        (home / "peers.dat.history").write_text(
            f"# DINERO_LOCAL_PEER_HISTORY_V1\n{PEER}:20999 8 6 {now} {IDENTITY} 42 {now}\n"
        )
        for trial in (1, 2):
            run_once(home, daemon, build / "dinero-cli", rpc_port, wallet_port, args.discovered_towers)
            print(f"PASS {trial}/2. Local history restored and portable contacts clean.", flush=True)


if __name__ == "__main__":
    main()
