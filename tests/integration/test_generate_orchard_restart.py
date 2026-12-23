#!/usr/bin/env python3
"""generatetoaddress across Orchard activation, invalidation and restart.

Runs the real daemon and HTTP RPC on the fixture's regtest schedule, where
Orchard activates at height 102. The merkle root is the #458 gate: the target
and its replacement are each the first block a fresh process mines on the same
parent, so only the random per-process extranonce session can separate them.
The block hash also depends on the clock and would not prove that.
"""

import shutil
import sys

from test_orchard_daemon_wallet_cycle import Node, RpcError


def main():
    if not __debug__:
        raise RuntimeError("This regtest requires Python assertions")
    assert len(sys.argv) == 3
    node = Node(sys.argv[1], sys.argv[2])
    print(f"Private isolated evidence: {node.root}", flush=True)
    try:
        node.start()
        created = node.rpc("wallet.createhd", [node.wallet, 12, "", node.password])
        assert created["success"] is True
        created.clear()  # Never archive mnemonic material.
        assert node.rpc("wallet.unlock", [node.password, 3600])["success"] is True
        address = node.rpc("wallet.getnewaddress", ["taproot", "orchard generate"])["address"]
        node.generate(101, address)
        node.migrate_storage()  # Orchard blocks need the separated layout.
        node.generate(2, address)
        print("PASS generatetoaddress mined across Orchard activation", flush=True)
        parent = node.mine(address)
        assert node.rpc("getblockcount") == 104
        print("PASS mining.getjob extended the generated chain", flush=True)

        node.stop()
        node.start()
        target, = node.generate(1, address)
        target_header = node.rpc("getblockheader", [target])
        node.rpc("blockchain.invalidateblock", [target])
        assert node.rpc("getbestblockhash") == parent

        node.stop()
        node.start()
        assert node.rpc("getbestblockhash") == parent
        replacement, = node.generate(1, address)
        header = node.rpc("getblockheader", [replacement])
        assert header["previousblockhash"] == target_header["previousblockhash"] == parent
        assert header["merkleroot"] != target_header["merkleroot"], "coinbase repeated across restart"
        assert replacement != target
        assert node.rpc("wallet.unlock", [node.password, 3600])["success"] is True
        before = node.rpc("wallet.getbalance")
        for invalid in ([0], {"nblocks": -1}):
            try:
                refused = node.raw("generate", invalid)
            except RpcError as exc:
                assert exc.code == -32602
            else:
                assert refused["error"]["code"] == -32602
            assert node.rpc("getbestblockhash") == replacement
        generated, = node.rpc("generate", [1])["blocks"]
        assert node.rpc("getbestblockhash") == generated
        assert node.rpc("getblockheader", [generated])["previousblockhash"] == replacement
        # One old reward matures at this height. An equivalent new reward
        # must be attributed to this wallet, not the walletless fixture.
        def reward_credited():
            after = node.rpc("wallet.getbalance")
            return (after["confirmed"] == before["confirmed"] + 100 and
                    after["immature"] == before["immature"])

        node.wait(reward_credited, "generated reward credited to active wallet")
        print("PASS generate mined an Orchard block for the selected wallet", flush=True)
        first, last = node.rpc("generate", {"nblocks": 2})["blocks"]
        assert node.rpc("getblockheader", [first])["previousblockhash"] == generated
        assert node.rpc("getblockheader", [last])["previousblockhash"] == first
        assert node.rpc("getbestblockhash") == last
        print("PASS generate respects named counts and refuses invalid counts", flush=True)
        node.stop()
        print("PASS generatetoaddress replaced an invalidated Orchard block after restart", flush=True)
    finally:
        if node.process is not None and node.process.poll() is None:
            node.stop()
    shutil.rmtree(node.root)


if __name__ == "__main__":
    main()
