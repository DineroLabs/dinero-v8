#!/usr/bin/env python3
"""Three nodes in a row, A - B - C, and A comes back with a longer branch.

C only knows B, and nobody mines another block. B has to fetch the whole branch
from the one node that has it, without waiting for C, which does not. Then B has
to tell C that its chain changed, although no new block brought it there.

The branch is much longer than the one it replaces. Both nodes have to follow it
to its end at once, not one block at a time with a pause after each.
"""
import argparse
from contextlib import ExitStack
import shutil

from test_dinero_unupgraded_miner import PeerNode

if not __debug__:
    raise RuntimeError("Regtest assertions require unoptimized Python")

# Nobody here owns them. Different ones keep the blocks of both branches apart.
ONE = "rdin1pxttmnpze5s0mwzeewnvddjejnxpeayy5uxsetvnsxe6serry5sxqnz6h64"
OTHER = "rdin1pzuexyzg0kl8j3lv3gldgykjftzm57dx8rhcjev9ydn7r2l9asnfsv7ts0m"
BASE, SHORT, LONG = 104, 6, 36


def same_tip(leader, node, seconds):
    want = leader.tip()
    node.wait(lambda: node.tip() == want, f"{node.name} at {want} of {leader.name} ({node.tip()})", seconds)


def run(a, b, c):
    b.generate(101, ONE)
    while b.tip()[0] < BASE:
        b.mine(ONE)
    same_tip(b, a, 120)
    same_tip(b, c, 120)
    a.stop()
    a.peers = []
    a.start()
    for _ in range(SHORT):
        b.mine(ONE)
    same_tip(b, c, 120)
    for _ in range(LONG):
        a.mine(OTHER)
    a.stop()
    a.peers = [b]
    a.start()
    same_tip(a, b, 40)
    lines = (b.root / f"process-{b.starts}.log").read_text(errors="replace").splitlines()
    waited = [line for line in lines if "Request deadline expired" in line]
    assert not waited, waited
    assert any(f"REORG DETECTED: disconnect={SHORT} blocks" in line for line in lines), "no branch was replaced"
    print("PASS the middle node fetched the longer branch without waiting for a node that lacks it", flush=True)
    same_tip(b, c, 40)
    print("PASS its neighbour heard of the change without a new block", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("--keep", action="store_true", help="keep the node folders")
    args = parser.parse_args()
    b = PeerNode(args.daemon, args.storage_migrator, "B")
    nodes = [b, PeerNode(args.daemon, args.storage_migrator, "A", [b]), PeerNode(args.daemon, args.storage_migrator, "C", [b])]
    with ExitStack() as stack:
        for node in nodes:
            node.pow_profile = b.pow_profile
            print(node.name, node.root, flush=True)
            if not args.keep:
                stack.callback(shutil.rmtree, node.root)
            stack.callback(node.stop)
            node.start()
        run(nodes[1], b, nodes[2])


if __name__ == "__main__":
    main()
