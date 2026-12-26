#!/usr/bin/env python3
"""A wallet is restored from its words after the switch to the Dinero pool.

OWNER keeps running. Its account holds old and new private coins, and it pays
while some old ones still wait for their update. Other nodes restore the same
words and must show the same balance, history and messages, and then spend.

  full    The node downloaded every block and has the upgraded wallet index.
  before  It started from a snapshot from before the switch.
  after   It started from a snapshot from after the switch.

The desktop restores on a node that has every block and refuses it on one that
started from a snapshot. There it is the phones' way: they restore without a
rescan and ask for each next step of the recovery.
"""
import argparse
from contextlib import ExitStack
import shutil
import subprocess
import time

from test_dinero_private_funding import FORK, info, migrate, request
from test_dinero_private_wallet import MEMO, balance, made, received
from test_dinero_unupgraded_miner import PeerNode
from test_orchard_daemon_wallet_cycle import RpcError

if not __debug__:
    raise RuntimeError("Regtest assertions require unoptimized Python")

ACCOUNT, NOTE, DEPOSIT = 0, 100000, 5000000
BEFORE, AFTER = FORK - 8, FORK + 4


class Node(PeerNode):
    def __init__(self, args, name, peers=(), snapshot=None, source=None):
        super().__init__(args.daemon, args.storage_migrator, name, peers, ["--dinero-light-regtest"])
        self.snapshot = snapshot
        if snapshot:  # The headers up to its block, as a snapshot node has them.
            shutil.copyfile(source.datadir / "regtest-pow-profile", self.datadir / "regtest-pow-profile")
            shutil.copytree(source.datadir / "headers", self.datadir / "headers")

    def start(self, extra=()):
        if self.snapshot:
            extra = [*extra, "--assumeutxo_forward_connect=1", "--utreexo.checkpoint_interval=1",
                     f"--assumeutxo_snapshot={self.snapshot}"]
        super().start(extra)

    def check_profile(self):
        if not self.peers:  # A connected node is already busy with its peer's blocks.
            super().check_profile()


def view(node):
    rows = [(r["txid"], r["height"], r["amount_una"], r["scope"], r["memo_hex"]) for r in received(node, ACCOUNT)]
    listed = node.rpc("wallet.orchard.listaccounts", {})["accounts"]
    return {"balance": balance(node, ACCOUNT), "made": made(node, ACCOUNT), "received": sorted(rows),
            "address": [r["first_receive_address"] for r in listed if r["account"] == ACCOUNT]}


def pay(node, amount, **where):
    node.synced(ACCOUNT)
    ask, send = ("withdrawalinfo", "withdraw") if where.pop("public", False) else ("dineropaymentinfo", "senddinero")
    review = {"account": ACCOUNT, "amount_una": amount, **where}
    offer = node.rpc("wallet.orchard." + ask, review)
    return node.rpc("wallet.orchard." + send, {**review, "quote": offer["quote"]})["txid"]


def dump(owner, name):
    path = owner.root / name
    assert owner.rpc("blockchain.dumptxoutset", [str(path)])["base_height"] == owner.rpc("getblockcount")
    return path


def history(owner):
    """Old coins, one of two updates, a deposit, a payment and a withdrawal. Returns the words."""
    created = owner.rpc("wallet.createhd", [owner.wallet, 12, "", owner.password])
    assert owner.rpc("wallet.unlock", [owner.password, 3600])["success"]
    owner.refresh_wallet_binding()
    public = owner.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    owner.generate(101, public)
    owner.mine(public)
    old = owner.rpc("wallet.orchard.createaccount", {"account": ACCOUNT})["address"]
    for number in (1, 2, 3):
        owner.synced(ACCOUNT)
        owner.ready("shield", request(owner, ACCOUNT, number, [(old, NOTE + i) for i in range(4)]), check_restart=False)
        owner.mine(public)
    owner.generate(BEFORE - owner.rpc("getblockcount"), public)
    before = dump(owner, "before.snapshot")
    owner.generate(FORK - 1 - BEFORE, public)

    migrate(owner, ACCOUNT)
    owner.mine(public)
    owner.synced(ACCOUNT)
    new = info(owner, ACCOUNT)["address"]
    owner.ready("shield", request(owner, ACCOUNT, 9, [(new, DEPOSIT)]), check_restart=False)
    owner.mine(public)
    # A payment and a withdrawal while four old coins still wait for their update.
    waiting = balance(owner, ACCOUNT)[2]
    assert waiting > 4 * NOTE and info(owner, ACCOUNT)["updates"] == 1
    paid = pay(owner, 200000, address=new, memo_hex=MEMO)
    block = owner.mine(public)
    assert owner.rpc("getblock", [block, 1])["tx"][1:] == [paid]
    out = pay(owner, 300000, address=public, public=True)
    block = owner.mine(public)
    assert owner.rpc("getblock", [block, 1])["tx"][1:] == [out] and balance(owner, ACCOUNT)[2] == waiting
    print("PASS private coins are paid and withdrawn while old ones still wait for their update", flush=True)
    owner.generate(AFTER - owner.rpc("getblockcount"), public)
    after = dump(owner, "after.snapshot")
    owner.generate(10, public)  # A node loads a snapshot only once it is buried.
    return created["mnemonic"], public, before, after


def upgrade_index(node, program):
    """`dinerod --upgrade-wallet-index-v3`, which itself refuses these test folders.

    The test program has a regtest schedule of its own, and a folder is bound to
    one. The upgrade does not look at it, so the folder shows that one meanwhile."""
    def call(what, folder):
        done = subprocess.run([program, what, f"--datadir={folder}"], capture_output=True, text=True, timeout=120)
        assert done.returncode == 0, done.stdout + done.stderr
        return done.stdout
    other = node.root / "other"
    other.mkdir()
    call("--fixture-bind-profile-only", other)
    bound, own = node.datadir / "regtest-pow-profile", node.root / "own-profile"
    shutil.copyfile(bound, own)
    shutil.copyfile(other / "regtest-pow-profile", bound)
    assert "PASS wallet index v3" in call("--fixture-upgrade-wallet-index-v3", node.datadir)
    shutil.copyfile(own, bound)


def restored(node, owner, words, index_upgrade):
    """The wallet comes back from its words as a user would do it."""
    node.wait(lambda: node.tip() == owner.tip(), f"{node.name} at the owner's block", 120)
    if not node.snapshot:  # What the node asks for before it serves a restored wallet.
        node.stop()
        upgrade_index(node, index_upgrade)
        node.start()
    ask = {"name": node.wallet, "mnemonic": words, "rescan": not node.snapshot}
    if node.snapshot:  # It cannot read the older blocks, so the public coins could not be found.
        def checking():
            return node.rpc("blockchain.getbackgroundvalidationprogress", [])["assumeutxo_active"]
        if node.name == "after":  # The refusal does not end with the check of the older blocks.
            node.wait(lambda: not checking(), "the end of the check of the older blocks", 180)
        try:
            raise AssertionError(node.rpc("wallet.restore", {**ask, "rescan": True}))
        except RpcError as refused:
            assert refused.rpc_message.startswith("Snapshot-aware wallet recovery is required"), refused.rpc_message
            assert "synced from the first block" in refused.rpc_message, refused.rpc_message
        assert not list((node.datadir / "wallets").glob("*.db")), "the refused restore left a wallet"
    done = node.rpc("wallet.restore", ask)
    assert done["success"]
    # Without the older blocks its public coins are missing: said, not hidden.
    assert ("does not have the older blocks" in done.get("warning", "")) == bool(node.snapshot), done.get("warning")
    assert node.rpc("wallet.encrypt", [node.password])["success"]
    assert node.rpc("wallet.unlock", [node.password, 3600])["success"]
    node.refresh_wallet_binding()
    recover(node)


def recover(node):
    def complete():
        try:  # The node recovers by itself too, and refuses a question in between.
            step = node.rpc("wallet.orchard.recoveraccount0", {})
            return step["complete"] and step["checkpoint_height"] == node.rpc("getblockcount")
        except RpcError as error:
            # Either its private history is being read, or the wallet is still being set up.
            assert any(x in error.rpc_message for x in ("Recovery requires", "is not available on this node yet")), \
                error.rpc_message
            return False
    node.wait(complete, f"{node.name}: the private coins from the words", 180)


def copy_status(node):
    """What the node says about copying this wallet folder into a new one."""
    done = subprocess.run([node.binary, "--adopt-wallets-status", f"--from={node.datadir}",
                           f"--datadir={node.root / 'copied'}"], capture_output=True, text=True, timeout=60)
    assert done.stdout.startswith("adopt_wallets_status_version=1\n"), done
    assert not (node.root / "copied").exists()
    return "reason=source_private_accounts\n" in done.stdout


def rescan_is_refused(node, owner, public):
    """The scan button on a node without the older blocks gives the reason and leaves the coins alone."""
    node.wait(lambda: node.tip() == owner.tip(), "the owner's block", 120)
    def created():
        try:
            return node.rpc("wallet.createhd", [node.wallet, 12, "", node.password])["success"]
        except RpcError:  # Until the node has checked its private history.
            return False
    node.wait(created, "a new wallet on the snapshot node")
    assert node.rpc("wallet.unlock", [node.password, 3600])["success"]
    node.refresh_wallet_binding()
    mine = node.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    owner.rpc("wallet.sendtoaddress", [mine, 1.0])
    owner.mine(public)
    node.wait(lambda: node.tip() == owner.tip(), "the block with its public coin")
    def coins():
        return node.rpc("wallet.getbalance")["total"], node.rpc("wallet.listunspent")
    node.wait(lambda: coins()[0] == 1.0, "its public coin")
    had = coins()
    for start in ([], [node.tip()[0] // 2]):
        try:
            raise AssertionError(node.rpc("wallet.rescanblockchain", start))
        except RpcError as refused:
            assert "does not have the older blocks" in refused.rpc_message, refused.rpc_message
        assert coins() == had, (coins(), had)


def run(args, stack):
    def begin(node):
        print(node.name, node.root, flush=True)
        if not args.keep:
            stack.callback(shutil.rmtree, node.root)
        stack.callback(node.stop)
        node.start()
        return node

    owner = begin(Node(args, "owner"))
    words, public, before, after = history(owner)
    sources = {"full": None, "before": before, "after": after}
    for case in args.case or sources:
        began = time.monotonic()
        node = begin(Node(args, case, [owner], sources[case], owner))
        restored(node, owner, words, args.index_upgrade)
        assert view(node) == view(owner), (view(node), view(owner))
        print(f"PASS {case}: the same balance, history and messages came back from the words", flush=True)
        # The restored wallet spends, and the owner's wallet sees it.
        sent = [migrate(node, ACCOUNT)[0]] if info(node, ACCOUNT)["updates"] else []
        sent.append(pay(node, 100000, address=info(owner, ACCOUNT)["address"], memo_hex=MEMO))
        if not node.snapshot:  # Its public coins came back too.
            node.synced(ACCOUNT)
            deposit = request(node, ACCOUNT, 20, [(info(node, ACCOUNT)["address"], 80000)])
            sent.append(node.ready("shield", deposit, check_restart=False))
        owner.wait(lambda: set(sent) <= set(owner.rpc("getrawmempool")), "its transactions at the owner")
        owner.mine(public)
        node.wait(lambda: node.tip() == owner.tip(), "the next block")
        if node.snapshot:
            recover(node)
        assert view(node) == view(owner) and {row["txid"] for row in received(owner, ACCOUNT)} >= set(sent)
        assert balance(owner, ACCOUNT)[1:] == (0, 0, 0)
        print(f"PASS {case}: it spends, and both wallets agree ({time.monotonic() - began:.0f} s)", flush=True)
        node.stop()
        # Its private accounts can be read in another folder only if this node has every block.
        assert copy_status(node) == bool(node.snapshot)
        if case == "after":
            node = begin(Node(args, "scan", [owner], after, owner))
            rescan_is_refused(node, owner, public)
            node.stop()
            print("PASS a scan the node cannot do is refused with the reason, and the coins stay", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("index_upgrade", help="test_orchard_wallet_cycle_daemon, for its offline index upgrade")
    parser.add_argument("--case", choices=("full", "before", "after"), action="append")
    parser.add_argument("--keep", action="store_true", help="keep the node folders")
    args = parser.parse_args()
    with ExitStack() as stack:
        run(args, stack)


if __name__ == "__main__":
    main()
