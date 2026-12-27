#!/usr/bin/env python3
"""A node asks again for a block, and the next block comes before the answer.

The node has its own block at some height. The rival of its neighbour comes in the
short form, which lacks the proof section, and is kept. The next block makes the
rival the better one: now the node needs a complete copy and asks for it. Before
the answer it gets the short form of the next block, over the same connection. It
has to go on reading, or it never gets the block that it waits for. It has only
this one neighbour, so nobody else can help.
"""
import argparse
from contextlib import ExitStack
import shutil
import socket
import struct
import threading

from test_dinero_unupgraded_miner import PeerNode
from test_orchard_multinode_cycle import free_ports

if not __debug__:
    raise RuntimeError("Regtest assertions require unoptimized Python")

# Nobody here owns them.
PAYOUT = "rdin1pxttmnpze5s0mwzeewnvddjejnxpeayy5uxsetvnsxe6serry5sxqnz6h64"
OTHER = "rdin1pzuexyzg0kl8j3lv3gldgykjftzm57dx8rhcjev9ydn7r2l9asnfsv7ts0m"
BASE = 104


def wire(block):
    return bytes.fromhex(block)[::-1]


class Between:
    """Stands between the node and its neighbour, and settles which message comes first.
    The node gets the block on top of `fork` in the short form. When it asks for that
    block again, it gets the short form of the block on top of `rival` first."""

    def __init__(self, target):
        self.target, self.ports = target, [None, free_ports(1)[0]]
        self.fork = self.rival = self.short = self.again = None
        self.waiting, self.first, self.sent, self.closed = [], False, False, False
        self.listener = socket.create_server(("127.0.0.1", self.ports[1]))
        self.sockets = [self.listener]
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while not self.closed:
            try:
                node = self.listener.accept()[0]
                other = socket.create_connection(("127.0.0.1", self.target))
            except OSError:
                return
            self.sockets += [node, other]
            threading.Thread(target=self.forward, args=(node, other, self.to_neighbour), daemon=True).start()
            threading.Thread(target=self.forward, args=(other, node, self.to_node), daemon=True).start()

    def to_neighbour(self, command, message):
        # The neighbour does not hear of the node's own block.
        return [] if self.fork and command in (b"cmpctblock", b"inv") else [message]

    def to_node(self, command, message):
        if not self.fork or self.sent:
            return [message]
        parent = message[28:60]
        if not self.first:
            if command in (b"inv", b"headers"):
                self.waiting.append(message)  # These would make it ask for the whole block.
                return []
            if command != b"cmpctblock" or parent != self.fork:
                return [message]
            self.first = True
            return [message, *self.waiting]
        if command == b"cmpctblock" and parent == self.rival:
            self.short = message
        elif command == b"block" and parent == self.fork:
            self.again = message
        else:
            return [message]
        if not self.short or not self.again:
            return []
        self.sent = True
        return [self.short, self.again]

    def forward(self, source, target, choose):
        try:
            with source.makefile("rb") as stream:
                while header := stream.read(24):
                    payload = stream.read(struct.unpack_from("<I", header, 16)[0])
                    for message in choose(header[4:16].rstrip(b"\0"), header + payload):
                        target.sendall(message)
        except OSError:
            pass
        finally:
            for one in (source, target):
                one.close()

    def close(self):
        self.closed = True
        for one in self.sockets:
            one.close()


def run(miner, between, node):
    node.wait(lambda: node.tip() == miner.tip(), "the node at the neighbour's block", 120)
    between.fork = wire(miner.tip()[1])
    node.mine(OTHER)
    own = node.tip()
    miner.mine(PAYOUT)
    rival = miner.tip()
    assert own[0] == rival[0] == BASE + 1 and own != rival, (own, rival)
    between.rival = wire(rival[1])
    node.wait(lambda: between.first, "the short form of the rival", 60)
    log = node.root / f"process-{node.starts}.log"
    kept = f"Added block: height={rival[0]} hash={rival[1][:16]}".encode()
    node.wait(lambda: kept in log.read_bytes(), "the rival in the node", 60)
    assert node.tip() == own
    miner.mine(PAYOUT)
    want = miner.tip()
    assert want[0] == BASE + 2
    node.wait(lambda: between.sent, "the node's second request for the rival", 60)
    # Else the block that was held back is no second copy, and nothing is tested here.
    assert f"Discarded a damaged copy of block {rival[1]}".encode() in log.read_bytes()
    node.wait(lambda: node.tip() == want, f"the node at {want}, not at its own {own}", 40)
    print("PASS a node goes on reading while it waits for a block", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("--keep", action="store_true", help="keep the node folders")
    args = parser.parse_args()
    miner = PeerNode(args.daemon, args.storage_migrator, "miner")
    with ExitStack() as stack:
        def start(one):
            print(one.name, one.root, flush=True)
            if not args.keep:
                stack.callback(shutil.rmtree, one.root)
            stack.callback(one.stop)
            one.start()
        start(miner)
        miner.generate(101, PAYOUT)
        while miner.tip()[0] < BASE:
            miner.mine(PAYOUT)
        between = Between(miner.ports[1])
        stack.callback(between.close)
        node = PeerNode(args.daemon, args.storage_migrator, "node", [between])
        node.pow_profile = miner.pow_profile
        start(node)
        run(miner, between, node)


if __name__ == "__main__":
    main()
