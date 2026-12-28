#!/usr/bin/env python3
"""A payment that was sent stays sent: after a crash, after a restart, and for peers that connect later."""
import argparse
from contextlib import ExitStack
import shutil

from test_dinero_private_funding import FORK, info, migrate, request
from test_dinero_private_wallet import start
from test_dinero_unupgraded_miner import PeerNode

if not __debug__:
    raise RuntimeError("Regtest assertions require unoptimized Python")


def pay(node, account=17, amount=100000):
    node.synced(3)
    review = {"account": 3, "address": info(node, account)["address"], "amount_una": amount}
    offer = node.rpc("wallet.orchard.dineropaymentinfo", review)
    sent = node.rpc("wallet.orchard.senddinero", {**review, "quote": offer["quote"]})
    assert sent["admitted"]
    return sent["txid"]


def pay_public(node):
    address = node.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    return node.rpc("wallet.sendtoaddress", [address, 1.0])["txid"]


def restart(node, crash=False):
    if crash:
        node.process.kill()
        node.process.wait()
        node.process = None
    else:
        node.stop()
    node.start()


def again(node, crash=False):
    """The same node after a crash or a normal stop, with its wallet open."""
    restart(node, crash)
    node.rpc("wallet.open", [node.wallet])
    assert node.rpc("wallet.unlock", [node.password, 3600])["success"]
    node.refresh_wallet_binding()


def waiting(node):
    return sorted(node.rpc("getrawmempool"))


def prepare(owner):
    """Private coins in the Dinero pool. Two of them, so that two payments can wait."""
    public, old = start(owner)
    owner.ready("shield", request(owner, 3, 1, [(old[3], 900000)]), check_restart=False)
    owner.mine(public)
    owner.generate(FORK - 1 - owner.rpc("getblockcount"), public)
    migrate(owner, 3)
    owner.mine(public)
    return public


def crash(owner, peer):
    public = prepare(owner)
    sent = sorted([pay(owner), pay_public(owner)])
    assert waiting(owner) == sent
    free = info(owner, 3)["available_una"]
    again(owner, crash=True)
    assert waiting(owner) == sent, (waiting(owner), sent)
    assert info(owner, 3)["available_una"] == free
    print("PASS a private and a public payment are still waiting after a crash", flush=True)
    block = owner.mine(public)
    assert sorted(owner.rpc("getblock", [block, 1])["tx"][1:]) == sent and waiting(owner) == []
    print("PASS both are mined", flush=True)


def mined(owner, peer):
    """The saved list is older than the chain: its private payment was mined since."""
    public = prepare(owner)
    first = pay(owner)
    again(owner)
    assert waiting(owner) == [first]
    assert owner.rpc("getblock", [owner.mine(public), 1])["tx"][1:] == [first]
    again(owner, crash=True)
    assert waiting(owner) == []
    second = pay(owner, amount=50000)
    for number in (1, 2):
        again(owner)
        assert waiting(owner) == [second], (number, waiting(owner), second)
    print("PASS the next payment is saved although an older one cannot come back", flush=True)


def offer(owner, peer):
    public = prepare(owner)
    first = pay(owner)
    assert owner.rpc("getconnectioncount") == 0
    peer.start()  # Far behind: it can take the payment only when it has the blocks.
    peer.wait(lambda: peer.tip() == owner.tip(), "the peer's blocks", 120)
    peer.wait(lambda: waiting(peer) == [first], "the payment that was sent before it connected", 150)
    print("PASS a peer that connected later and was behind gets the payment", flush=True)
    owner.mine(public)
    peer.wait(lambda: peer.tip() == owner.tip() and waiting(peer) == [], "the block with the payment", 60)

    peer.stop()
    second = pay(owner, amount=50000)
    again(owner)  # Now it comes from the saved list, and the next repeat is a minute away.
    peer.start()
    peer.wait(lambda: waiting(peer) == [second], "the payment on connecting", 40)
    print("PASS a peer gets the payment when it connects", flush=True)

    # It is not the peer's own payment, so the peer saves it with the next repeat.
    saved = peer.datadir / "mempool.dat"
    before = saved.stat().st_size if saved.exists() else 0
    peer.wait(lambda: saved.exists() and saved.stat().st_size > before, "the peer's saved list", 90)
    owner.stop()
    restart(peer, crash=True)
    assert waiting(peer) == [second], waiting(peer)
    print("PASS the peer still has it after a crash, without the sender", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("--case", choices=("crash", "mined", "offer"), required=True)
    parser.add_argument("--keep", action="store_true", help="keep the node folders")
    args = parser.parse_args()
    owner = PeerNode(args.daemon, args.storage_migrator, "owner")
    peer = PeerNode(args.daemon, args.storage_migrator, "peer", peers=[owner])
    with ExitStack() as stack:
        for node in (owner, peer):
            print(node.name, node.root, flush=True)
            if not args.keep:
                stack.callback(shutil.rmtree, node.root)
            stack.callback(node.stop)
        owner.start()
        {"crash": crash, "mined": mined, "offer": offer}[args.case](owner, peer)


if __name__ == "__main__":
    main()
