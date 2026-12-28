#!/usr/bin/env python3
"""Two miners find a block at the same moment, as happens on every network.

One block has a payment, the other was begun before it. The node in the middle
takes the other one, and the next block comes on top of the one with the payment.
It has to go over to that one at once: the copy that it kept, or asks for, has to
be complete, with the proof for the coins that the payment spends.
"""
import argparse
from contextlib import ExitStack
import shutil
import signal

from test_dinero_unupgraded_miner import PeerNode
from test_orchard_daemon_wallet_cycle import RpcError

if not __debug__:
    raise RuntimeError("Regtest assertions require unoptimized Python")

# Nobody here owns them. Different ones keep the two blocks apart.
ONE = "rdin1pxttmnpze5s0mwzeewnvddjejnxpeayy5uxsetvnsxe6serry5sxqnz6h64"
OTHER = "rdin1pzuexyzg0kl8j3lv3gldgykjftzm57dx8rhcjev9ydn7r2l9asnfsv7ts0m"
BASE = 104


def same_tip(leader, node, seconds):
    want = leader.tip()
    node.wait(lambda: node.tip() == want, f"{node.name} at {want} of {leader.name} ({node.tip()})", seconds)


def logs(node):
    return "".join(path.read_text(errors="replace") for path in sorted(node.root.glob("process-*.log")))


def pay(payer):
    """The wallet answers "not yet" for a moment after each block."""
    sent = []

    def paid():
        try:
            sent[:] = [payer.rpc("wallet.sendtoaddress", [OTHER, 1.5])["txid"]]
            return True
        except RpcError:
            return False
    payer.wait(paid, "a payment", 60)
    return sent[0]


def hand_in(node, others, blocks):
    """Hand in both blocks while nobody can hear of the other one, on a machine of any speed."""
    node.process.send_signal(signal.SIGSTOP)
    try:
        for other, (_, found, block) in zip(others, blocks):
            assert other.rpc("mining.submit", found) == {}
            assert other.tip()[1] == block
    finally:
        node.process.send_signal(signal.SIGCONT)


def run(payer, middle, miner):
    assert payer.rpc("wallet.createhd", [payer.wallet, 12, "", payer.password])["success"]
    assert payer.rpc("wallet.unlock", [payer.password, 3600])["success"]
    payer.generate(101, payer.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"])
    while payer.tip()[0] < BASE:
        payer.mine(ONE)
    for turn in range(24):
        # Nodes that have just met know each other's height, as neighbours in a
        # network at rest do. They then send a new block in its short form too.
        same_tip(payer, middle, 120)
        middle.stop()
        middle.start()
        same_tip(middle, miner, 120)
        # Equal tips do not show that the miner has found the middle again.
        middle.wait(lambda: [node.rpc("getconnectioncount") for node in (middle, payer, miner)] == [2, 1, 1],
                    "both neighbours at the middle", 60)
        without = miner.solve(OTHER)
        payment = pay(payer)
        middle.wait(lambda: payment in middle.rpc("getrawmempool"), "the payment in the middle", 90)
        with_payment = payer.solve(ONE)
        short = "Broadcast cmpctblock to 1 near-tip peer(s)"
        before = logs(payer).count(short)
        hand_in(middle, (miner, payer), (without, with_payment))
        middle.wait(lambda: middle.tip() in (payer.tip(), miner.tip()), "one of the two blocks in the middle", 40)
        print(turn, *(f"{node.name} {node.tip()[1][:12]}" for node in (payer, middle, miner)), flush=True)
        # The short form follows within seconds. The next block of a real network comes later.
        payer.wait(lambda: logs(payer).count(short) > before, "the block with the payment in its short form", 60)
        if payer.tip() != middle.tip() == miner.tip():
            break
        payer.mine(ONE)
    else:
        raise AssertionError("the middle never took the block without the payment")
    assert payment in payer.rpc("getblock", [payer.tip()[1], 1])["tx"]
    payer.mine(ONE)
    # Two maintenance steps of five seconds each, and time for a slow machine.
    same_tip(payer, middle, 30)
    same_tip(payer, miner, 30)
    for node in (payer, middle, miner):
        unusable = [line for line in logs(node).splitlines()
                    if "Discarded a damaged copy" in line or "The proof attached to this copy" in line]
        assert not unusable, (node.name, unusable)
    print("PASS a block was replaced at once by another one of the same moment", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("--keep", action="store_true", help="keep the node folders")
    args = parser.parse_args()
    middle = PeerNode(args.daemon, args.storage_migrator, "middle")
    nodes = [middle, *(PeerNode(args.daemon, args.storage_migrator, name, [middle]) for name in ("payer", "miner"))]
    with ExitStack() as stack:
        for node in nodes:
            node.pow_profile = middle.pow_profile
            print(node.name, node.root, flush=True)
            if not args.keep:
                stack.callback(shutil.rmtree, node.root)
            stack.callback(node.stop)
            node.start()
        run(nodes[1], middle, nodes[2])


if __name__ == "__main__":
    main()
