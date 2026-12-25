#!/usr/bin/env python3
"""At the Option B fork, miners that did not upgrade must not hold up nodes that did.

Three nodes share one localhost peer network. OLD keeps the old Orchard rules
and mines on with an old-format payment at the fork height, which upgraded
nodes must refuse. OLD's branch has more work. NEW mines the upgraded branch.
OBSERVER is connected to both and must end on NEW's branch.
"""
import argparse
from contextlib import ExitStack
import shutil
import signal
import subprocess
import time

from test_dinero_migration_conservation import follow
from test_dinero_private_migration import ForkNode
from test_orchard_daemon_wallet_cycle import RpcError
from test_orchard_multinode_cycle import free_ports

if not __debug__:
    raise RuntimeError("Regtest assertions require unoptimized Python")


class PeerNode(ForkNode):
    """The enforced-PoW fixture node, on a real localhost peer network."""
    start_seconds = 90

    def __init__(self, binary, migrator, name, peers=(), extra=()):
        super().__init__(binary, migrator)
        self.name, self.peers, self.extra = name, peers, list(extra)
        self.ports = free_ports(3)
        self.config.write_text("lightning.oracles.enable=false\nwallet.socket.enable=false\n")

    def start(self, extra=()):
        self.wallet_binding = None
        self.starts += 1
        args = [self.binary, "--regtest", f"--datadir={self.datadir}", f"--conf={self.config}",
                f"--rpcport={self.ports[0]}", f"--port={self.ports[1]}",
                f"--wallet-socket-port={self.ports[2]}", "--listen=1", "--dnsseed=0",
                "--fixedseeds=0", "--discover=0", "--listenonion=0", "--utreexo=1",
                "--utreexo-bridge=1", "--regtest-enforce-pow", "--consensus-sixty-second-height=1",
                *[f"--addnode=127.0.0.1:{peer.ports[1]}" for peer in self.peers], *self.extra, *extra]
        with (self.root / f"process-{self.starts}.log").open("wb") as log:
            self.process = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=log, stderr=log)

        def listening():
            try:
                return isinstance(self.rpc("getblockcount"), int)
            except (OSError, ValueError, RpcError):
                return False
        self.wait(listening, f"{self.name} JSON-RPC listener", self.start_seconds)
        self.check_profile()

    def tip(self):
        return self.rpc("getblockcount"), self.rpc("getbestblockhash")


def run(old, new, observer):
    assert old.rpc("wallet.createhd", [old.wallet, 12, "", old.password])["success"]
    assert old.rpc("wallet.unlock", [old.password, 3600])["success"]
    old.refresh_wallet_binding()
    address = old.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    old.generate(101, address)
    old.mine(address)
    owned = old.rpc("wallet.orchard.createaccount", {"account": 17})["address"]
    old.synced(17)
    while old.rpc("getblockcount") < 119:
        old.mine(address)
    follow(new, old, 119)
    observer.wait(lambda: observer.tip() == old.tip(), "observer at the last common block")
    print("PASS all three nodes share block 119", flush=True)

    # The next block is the fork height. Only OLD can still make this payment.
    request = old.operation(17, "d8" + "00" * 31, [{"address": owned, "amount_una": 100000}])
    request["fee_una"] = 50000
    payment = old.ready("shield", request, check_restart=False)
    refused = [old.mine(address) for _ in range(5)]
    assert payment in old.rpc("getblock", [refused[0], 1])["tx"]
    time.sleep(8)
    print("observer after five old-rule blocks:", observer.tip(), "new:", new.tip(), flush=True)
    assert new.rpc("getblockcount") == observer.rpc("getblockcount") == 119

    accepted = [new.mine(address) for _ in range(2)]
    print("new branch:", new.tip(), "old branch:", old.tip(), flush=True)
    observer.wait(lambda: observer.tip() == (121, accepted[-1]), "observer on the upgraded branch", 120)
    print("PASS observer follows the upgraded branch although the refused one has more work", flush=True)
    accepted += [new.mine(address) for _ in range(2)]
    observer.wait(lambda: observer.tip() == (123, accepted[-1]), "observer still following", 60)
    assert old.rpc("getblockhash", [120]) == refused[0]
    print("PASS observer keeps following it", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("--keep", action="store_true", help="keep the node folders")
    args = parser.parse_args()
    old = PeerNode(args.daemon, args.storage_migrator, "old", extra=["--regtest-old-shielded-rules"])
    new = PeerNode(args.daemon, args.storage_migrator, "new", peers=[old])
    observer = PeerNode(args.daemon, args.storage_migrator, "observer", peers=[old, new])
    with ExitStack() as stack:
        for node in (old, new, observer):
            print(node.name, node.root, flush=True)
            if not args.keep:
                stack.callback(shutil.rmtree, node.root)
            stack.callback(node.stop)
            node.start()
        run(old, new, observer)


if __name__ == "__main__":
    main()
