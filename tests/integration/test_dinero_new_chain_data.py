#!/usr/bin/env python3
"""A wallet with private coins meets chain data that its node downloaded anew.

A private account keeps its place in the node's own record of the blocks. The
record of new chain data is another one as soon as the old node had ever changed
its chain, or when the new node starts from a snapshot. The wallet's history has
settled payments, one that waits for a block, and coins that wait for an update.

  download  The chain data is deleted and downloaded again.
  copy      It is deleted and the node starts from a snapshot, where the wallet
            also follows a new block. Then the wallet is copied into a new folder
            with every block, and the chain data of that folder is deleted too.
  public    A wallet without private coins. After a start from a snapshot the
            node cannot prove its older coins, and says so. With every block they
            are back.
"""
import argparse
from contextlib import ExitStack
import shutil
import subprocess
import time

from test_dinero_restored_wallet import ACCOUNT, Node, dump, history, pay, public_coins_missing, view
from test_orchard_daemon_wallet_cycle import RpcError

if not __debug__:
    raise RuntimeError("Regtest assertions require unoptimized Python")

ELSEWHERE = "rdin1pxttmnpze5s0mwzeewnvddjejnxpeayy5uxsetvnsxe6serry5sxqnz6h64"  # Nobody here owns it.
CHAIN_DATA = ("blockchain", "blocks", "headers", "mempool.dat", "mining_state.dat")


def together(node, other, seconds=600):  # A slow disk needs about a second for each block.
    node.wait(lambda: node.tip() == other.tip(), f"{node.name} at the block of {other.name}", seconds)


def switch(owner, miner, public):
    """The last block is replaced by two others."""
    block = owner.mine(public)
    together(miner, owner)
    miner.stop()
    owner.rpc("blockchain.invalidateblock", [block])
    other = owner.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    for _ in range(2):
        owner.mine(other)
    miner.start()
    together(miner, owner)
    assert owner.rpc("getblockhash", [owner.tip()[0] - 1]) != block


def delete_chain_data(node, keep=()):
    node.stop()
    for name in set(CHAIN_DATA) - set(keep):
        path = node.datadir / name
        shutil.rmtree(path) if path.is_dir() else path.unlink(missing_ok=True)


def shown(node):
    return {**view(node), "public": node.rpc("wallet.getbalance")["total"]}


def open_wallet(node):
    def opened():
        try:
            return bool(node.rpc("wallet.open", [node.wallet]))
        except RpcError:  # The node is still busy with its start.
            return False
    node.wait(opened, f"{node.name}: the wallet", 60)
    assert node.rpc("wallet.unlock", [node.password, 3600])["success"]
    node.refresh_wallet_binding()


def comes_back(node, miner, had, what, public=True):
    """All coins and the whole history are there, without a word from the user but the password."""
    began, seen = time.monotonic(), []
    together(node, miner)
    open_wallet(node)

    def same():
        try:
            shows = node.rpc("wallet.orchard.getbalance", {"account": ACCOUNT})
            seen[:] = [shows["confirmed_una"], shows["reserved_confirmed_una"]]  # Its waiting payment comes from the peer.
            return tuple(seen) == had["balance"][:2] and (not public or node.rpc("wallet.getbalance")["total"] == had["public"])
        except (RpcError, KeyError) as error:
            seen[:] = [getattr(error, "rpc_message", str(error))]
            return False
    try:
        node.wait(same, f"{node.name}: its coins", 400)
    except RuntimeError as error:
        raise AssertionError((what, seen, had)) from error
    now = shown(node) if public else {**view(node), "public": had["public"]}
    assert now == had, (what, now, had)
    print(f"PASS {what}: all coins and the history are there ({time.monotonic() - began:.0f} s)", flush=True)


def goes_on(node, miner, public, waiting):
    """The waiting payment gets its block, is undone with it and comes back; then a new one is made."""
    node.wait(lambda: waiting in node.rpc("getrawmempool"), "the waiting payment at its node")
    before = view(node)["balance"]
    held = before[1]
    assert held > 0
    block = node.mine(public)
    assert waiting in node.rpc("getblock", [block, 1])["tx"]
    after = view(node)
    assert after["balance"][1] == 0 and before[0] - held < after["balance"][0] < before[0], (before, after)
    switch(node, miner, public)  # This undoes a block that came after the repair.
    assert view(node) == after
    node.rpc("blockchain.invalidateblock", [node.rpc("getblockhash", [node.tip()[0] - 1])])
    node.rpc("blockchain.invalidateblock", [block])  # And this the block of the payment.
    assert view(node)["balance"][1] == held
    node.stop()
    node.start()
    assert node.rpc("wallet.open", [node.wallet]) and node.rpc("wallet.unlock", [node.password, 3600])["success"]
    node.refresh_wallet_binding()
    assert view(node)["balance"][1] == held
    node.wait(lambda: waiting in node.rpc("getrawmempool"), "the undone payment")
    other = node.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    for _ in range(4):
        node.mine(other)
    together(miner, node)
    assert view(node)["balance"] == after["balance"]
    sent = pay(node, 70000, address=node.rpc("wallet.orchard.migrationinfo", {"account": ACCOUNT})["address"])
    miner.wait(lambda: sent in miner.rpc("getrawmempool"), "a new payment at the other node")
    node.mine(other)
    assert view(node)["balance"][1] == 0
    print("PASS its waiting payment is mined, undone and mined again, and it pays anew", flush=True)


def saved_payment_returns(node, miner):
    """The first start of a copied folder is in two parts, and the first does not read the saved payments."""
    miner.stop()  # Only the node's saved list knows this public payment.
    address = node.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    sent = node.rpc("wallet.sendtoaddress", [address, 1.0])["txid"]
    delete_chain_data(node, keep=("mempool.dat",))
    miner.start()
    node.start()
    together(node, miner)
    node.wait(lambda: sent in node.rpc("getrawmempool"), "the saved payment after a new download", 90)
    print("PASS a saved public payment comes back after a new download", flush=True)


def only_public_coins(owner, begin):
    assert owner.rpc("wallet.createhd", [owner.wallet, 12, "", owner.password])["success"]
    assert owner.rpc("wallet.unlock", [owner.password, 3600])["success"]
    owner.refresh_wallet_binding()
    public = owner.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    owner.generate(110, public)
    snapshot = dump(owner, "public.snapshot")
    owner.generate(12, public)
    assert not owner.rpc("wallet.orchard.listaccounts", {})["accounts"]
    miner = begin("miner", [owner])
    together(miner, owner)

    def coins():
        try:
            return {k: v for k, v in owner.rpc("wallet.getbalance").items() if k in ("spendable", "immature", "total")}
        except RpcError as error:  # Busy with a block.
            return error.rpc_message
    owner.wait(lambda: isinstance(coins(), dict) and coins()["spendable"] > 0, "its coins", 60)
    had = coins()
    assert not public_coins_missing(owner)
    snapshot = shutil.copy(snapshot, miner.root / "public.snapshot")
    miner.stop()  # It connected to the owner until now.
    miner.peers, owner.peers = [], [miner]
    miner.start()

    delete_chain_data(owner)
    shutil.copytree(miner.datadir / "headers", owner.datadir / "headers")
    owner.snapshot = snapshot
    owner.start()
    together(owner, miner)
    open_wallet(owner)
    owner.wait(lambda: coins() != had and public_coins_missing(owner), "the reason why older coins are missing", 90)
    print("PASS a node without the older blocks says that public coins may be missing", flush=True)

    delete_chain_data(owner)
    owner.snapshot = None
    owner.start()
    together(owner, miner)
    open_wallet(owner)
    owner.wait(lambda: coins() == had, "its coins with every block", 90)
    assert not public_coins_missing(owner)
    print("PASS with every block all of them are there", flush=True)


def run(args, stack):
    def begin(node, start=True):
        print(node.name, node.root, flush=True)
        if not args.keep:
            stack.callback(shutil.rmtree, node.root)
        stack.callback(node.stop)
        if start:
            node.start()
        return node

    owner = begin(Node(args, "owner"))
    if args.case == "public":
        only_public_coins(owner, lambda name, peers: begin(Node(args, name, peers)))
        return
    _, public, _, snapshot = history(owner)
    miner = begin(Node(args, "miner", [owner]))
    owner.generate(100, public)  # Its payments settle: they leave the account for the archive.
    together(miner, owner)
    owner.synced(ACCOUNT)
    switch(owner, miner, public)
    switch(owner, miner, public)
    own = view(owner)
    assert not own["balance"][1] and own["balance"][2] and len(own["made"]) == 3, own
    waiting = pay(owner, 150000, address=owner.rpc("wallet.orchard.migrationinfo", {"account": ACCOUNT})["address"])
    owner.wait(lambda: view(owner)["balance"][1] > 0, "the coins held for the waiting payment")
    had = shown(owner)
    print("PASS a history with settled payments, chain switches and a payment that waits", owner.tip()[0], flush=True)

    owner.peers = [miner]
    delete_chain_data(owner)
    miner.stop()  # It connected to the owner until now. It keeps the waiting payment.
    miner.peers = []
    miner.start()
    if args.case == "download":
        owner.start()
        comes_back(owner, miner, had, "after a new download")
        goes_on(owner, miner, public, waiting)
        return

    shutil.copytree(miner.datadir / "headers", owner.datadir / "headers")
    snapshot = shutil.copy(snapshot, miner.root / "after.snapshot")
    owner.snapshot = snapshot
    owner.start()
    comes_back(owner, miner, had, "after a start from a snapshot", public=False)
    block = miner.mine(ELSEWHERE)
    assert waiting in miner.rpc("getblock", [block, 1])["tx"]
    together(owner, miner)
    assert view(owner)["balance"][1] == 0, view(owner)
    waiting = pay(owner, 150000, address=owner.rpc("wallet.orchard.migrationinfo", {"account": ACCOUNT})["address"])
    miner.wait(lambda: waiting in miner.rpc("getrawmempool"), "the next waiting payment at the other node")
    had = {**view(owner), "public": had["public"]}
    print("PASS the wallet follows a new block there, and pays", flush=True)
    owner.stop()
    copied = Node(args, "copied", [miner])
    copied.wallet, copied.password = owner.wallet, owner.password
    shutil.rmtree(copied.datadir)
    done = subprocess.run([copied.binary, "--adopt-wallets", f"--from={owner.datadir}", f"--datadir={copied.datadir}"],
                          capture_output=True, text=True, timeout=120)
    assert done.returncode == 0 and "result=adopted\n" in done.stdout, done
    shutil.copyfile(owner.datadir / "regtest-pow-profile", copied.datadir / "regtest-pow-profile")
    begin(copied)
    comes_back(copied, miner, had, "in a copy with every block")
    delete_chain_data(copied)
    copied.start()
    comes_back(copied, miner, had, "in the copy after a new download")
    goes_on(copied, miner, public, waiting)
    saved_payment_returns(copied, miner)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("--case", choices=("download", "copy", "public"), required=True)
    parser.add_argument("--keep", action="store_true", help="keep the node folders")
    args = parser.parse_args()
    with ExitStack() as stack:
        run(args, stack)


if __name__ == "__main__":
    main()
