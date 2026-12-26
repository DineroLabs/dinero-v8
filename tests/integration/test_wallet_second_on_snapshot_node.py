#!/usr/bin/env python3
"""A second wallet on a full node that was started from a snapshot.

Such a node has one wallet delivery receipt and cannot get the per-wallet (v3)
index, which is built from the first block. The first wallet is served. Any
other must be told so, before and after a restart; it must never be shown a
total of zero. A further wallet is refused before it is created, and the node
does not take the only place itself with an automatic "default" wallet.
Disposable regtest wallets and nodes only.
"""
from contextlib import ExitStack
import os
import shutil
import subprocess
import sys

from test_orchard_daemon_wallet_cycle import RpcError
from test_orchard_multinode_cycle import Follower, Miner, free_ports

BASE, BURIAL = 106, 8
READS = ("wallet.getbalance", "wallet.getwalletinfo", "wallet.listunspent")


class SnapshotNode(Follower):
    snapshot = None

    def start(self, extra=()):
        self.wallet_binding = None
        self.starts += 1
        self.ports = free_ports(3)
        args = [self.binary, "--regtest", f"--datadir={self.datadir}", f"--conf={self.config}",
                f"--rpcport={self.ports[0]}", f"--port={self.ports[1]}", f"--wallet-socket-port={self.ports[2]}",
                "--listen=0", "--dnsseed=0", "--fixedseeds=0", "--discover=0", "--listenonion=0",
                f"--connect=127.0.0.1:{self.connect_port}", "--utreexo=1", "--utreexo-bridge=1",
                "--assumeutxo_forward_connect=1", "--utreexo.checkpoint_interval=1",
                f"--assumeutxo_snapshot={self.snapshot}", *extra]
        with (self.root / f"process-{self.starts}.log").open("wb") as log:
            self.process = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=log, stderr=log)

        def listening():
            assert self.alive(), f"it stopped by itself: {self.process.returncode}"
            try:
                return isinstance(self.rpc("getblockcount"), int)
            except (OSError, ValueError, RpcError):
                return False
        self.wait(listening, "the snapshot-started node's JSON-RPC listener")

    def create(self, name):
        def created():
            try:
                answer = self.rpc("wallet.createhd", [name, 12, "", self.password])
            except RpcError as error:  # It loads the private history first.
                assert "Retry after history sync" in error.rpc_message, error.rpc_message
                return False
            assert answer["success"]
            answer.clear()
            return True
        self.wait(created, f"wallet {name}")

    def select(self, name):
        self.wallet = name
        self.rpc("wallet.open", [name])
        return self.rpc("wallet.unlock", [self.password, 3600])

    def read(self, method):
        """(reply, refusal text)"""
        try:
            reply = self.raw(method)
        except RpcError as error:
            return None, error.rpc_message or str(error)
        if isinstance(reply, dict) and "error" in reply:
            return reply, reply["error"]
        return reply, None


def main():
    if not __debug__:
        raise RuntimeError("This regtest requires Python assertions")
    os.environ.update(DINERO_TEST_AUTOMATIC_STORAGE_UPGRADE="1", DINERO_TEST_ORCHARD_CATALOG="1")
    with ExitStack() as cleanup:
        miner = Miner(sys.argv[1], sys.argv[2])
        cleanup.callback(shutil.rmtree, miner.root)
        cleanup.callback(miner.stop)
        miner.start()
        assert miner.rpc("wallet.createhd", [miner.wallet, 12, "", miner.password])["success"]
        miner.rpc("wallet.unlock", [miner.password, 3600])
        mine = miner.rpc("wallet.getnewaddress", ["taproot", "miner"])["address"]
        miner.generate(101, mine)
        while miner.rpc("getblockcount") < BASE:
            miner.mine(mine)

        node = SnapshotNode(sys.argv[1], "snapshot-started", miner.ports[1], migrator=sys.argv[2])
        cleanup.callback(shutil.rmtree, node.root)
        cleanup.callback(node.stop)
        node.snapshot = miner.root / "base.snapshot"
        assert miner.rpc("blockchain.dumptxoutset", [str(node.snapshot)])["base_height"] == BASE
        while miner.rpc("getblockcount") < BASE + BURIAL + 1:  # Loaded only once it is buried.
            miner.mine(mine)
        shutil.copyfile(miner.datadir / "regtest-pow-profile", node.datadir / "regtest-pow-profile")

        def follow():
            node.wait(lambda: node.rpc("getbestblockhash") == miner.rpc("getbestblockhash"), "the miner's chain", 120)

        def paid(name):
            """One block to a new address of the selected wallet."""
            miner.mine(node.rpc("wallet.getnewaddress", ["taproot", name])["address"])
            follow()

        def served(name, total):
            def ready():
                reply, refusal = node.read("wallet.getbalance")
                assert refusal is None or "catching up" in refusal, refusal
                return refusal is None and reply["total"] == total
            node.wait(ready, f"{name} at {total}")

        def refused(name, when):
            for method in READS:
                reply, refusal = node.read(method)
                assert refusal is not None, f"{method} answered for {name} {when}: {reply}"
                assert "--adopt-wallets" in refusal and "--upgrade-wallet-index-v3" not in refusal, refusal
                if isinstance(reply, dict):
                    assert reply["error_code"] == "wallet_requires_full_archive" and reply["retryable"] is False
                    assert not {"confirmed", "spendable", "total", "balance"} & set(reply), reply
            print(f"PASS the second wallet is refused with the folder copy {when}", flush=True)

        node.start()
        miner.mine(mine)
        follow()
        node.stop()
        node.start()
        follow()
        assert node.rpc("wallet.listwallets") in ([], {"wallets": []}), node.rpc("wallet.listwallets")
        print("PASS a restart before the first wallet makes no automatic one", flush=True)

        # Both exist before a block is delivered to either, as an older version allowed at any time.
        node.create("First")
        node.create("Second")
        node.select("First")
        paid("First")
        served("First", 100)
        answer = node.select("Second")
        assert answer.get("recovery_mode") == "requires_full_archive", answer
        paid("Second")
        refused("Second", "before a restart")
        node.stop()
        node.start()
        follow()
        node.select("Second")
        refused("Second", "after a restart")
        try:
            answer = node.raw("wallet.createhd", ["Third", 12, "", node.password])
            refusal = answer.get("error", "")
            assert not answer.get("mnemonic"), "a wallet was created"
        except RpcError as error:
            refusal = error.rpc_message
        assert "No wallet was created" in refusal, refusal
        assert "Third" not in str(node.rpc("wallet.listwallets"))
        print("PASS a further wallet is refused before it is created", flush=True)
        node.select("First")
        paid("First")
        served("First", 200)
        print("PASS the first wallet is still served", flush=True)


if __name__ == "__main__":
    main()
