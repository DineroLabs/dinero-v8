#!/usr/bin/env python3
"""The same words on two devices, and a payment that can never be mined.

One device makes a payment with all four coins while it is offline. The other
one pays with one of them, and that is mined. The first payment keeps its other
three coins until the block is 100 deep, as it could still win before that.
Then it lets go of them, and the wallet pays with all of them again.

  payment   The device that made the wallet is the offline one.
  restored  The device that restored it from the words is the offline one.
  rewards   One device: its payment also uses mining rewards of blocks that a
            longer branch replaced. Those coins do not exist any more.
"""
import argparse
from contextlib import ExitStack
import shutil
import time

from test_dinero_private_funding import FORK
from test_dinero_restored_wallet import Node, restored, upgrade_index
from test_orchard_daemon_wallet_cycle import RpcError

if not __debug__:
    raise RuntimeError("Regtest assertions require unoptimized Python")

CASES = ("payment", "restored", "rewards")
COIN, DEEP = 100 * 10**8, 100
ELSEWHERE = "rdin1pxttmnpze5s0mwzeewnvddjejnxpeayy5uxsetvnsxe6serry5sxqnz6h64"
OTHER_MINER = "rdin1pzuexyzg0kl8j3lv3gldgykjftzm57dx8rhcjev9ydn7r2l9asnfsv7ts0m"


def public(node):
    """The public balance. Right after a start the wallet may still read the chain."""
    shown = []

    def read():
        try:
            shown[:] = [node.rpc("wallet.getbalance")]
            return True
        except RpcError as error:
            assert "catching up" in error.rpc_message or "Read-complete" in error.rpc_message, error.rpc_message
            return False
    node.wait(read, f"{node.name}: a balance", 60)
    return {key: round(shown[0][key] * 10**8) for key in ("total", "spendable", "locked")}


def shows(node, total, locked, what):
    want = {"total": total, "spendable": total - locked, "locked": locked}
    try:
        node.wait(lambda: public(node) == want, what, 60)
    except RuntimeError:
        raise AssertionError((what, public(node), want))
    print(f"{node.name}: {what}: {locked / 10**8:.2f} of {total / 10**8:.2f} DIN held", flush=True)


def follow(node, other):
    node.wait(lambda: node.tip() == other.tip(), f"{node.name} at {other.name}'s block", 120)


def reconnect(node, peers):
    node.stop()
    node.peers = peers
    node.start()
    node.rpc("wallet.unlock", [node.password, 3600])
    node.refresh_wallet_binding()


def history(node):
    rows = node.rpc("wallet.listtransactions", [1000])
    return {row["txid"]: tuple(row.get(key) for key in ("status", "category", "address", "amount")) for row in rows}


def new_wallet(node):
    words = node.rpc("wallet.createhd", [node.wallet, 12, "", node.password])["mnemonic"]
    node.rpc("wallet.unlock", [node.password, 3600])
    node.refresh_wallet_binding()
    return words, node.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]


def pays_with_everything(node, miner, lost, total):
    """The coins are free: one payment takes all of them. The lost one stays in the history as expired."""
    assert history(node)[lost][0] == "Expired", history(node)[lost]
    paid = node.rpc("wallet.sendtoaddress", [ELSEWHERE, total / 10**8 - 1])["txid"]
    miner.wait(lambda: paid in miner.rpc("getrawmempool"), "the new payment at the other node")
    miner.mine(ELSEWHERE)
    follow(node, miner)
    # Once this one is as deep, it leaves the list as well, and only the list.
    miner.generate(DEEP, ELSEWHERE)
    follow(node, miner)
    node.wait(lambda: not node.rpc("wallet.listpendingpayments", [])["payments"], "an empty list of payments", 60)
    before = history(node)
    assert before[paid][0] != "Expired" and before[paid][1:3] == ("send", ELSEWHERE), before[paid]
    reconnect(node, [miner])
    follow(node, miner)
    node.wait(lambda: history(node) == before, "the same history after a restart", 60)


def joins_its_coins(node, miner):
    """A payment without a change output, of a wallet that has the older index."""
    total = public(node)["total"]
    # The index gets the coins of a scan a moment after the balance.
    node.wait(lambda: len(node.rpc("wallet.listunspent", [])) > 1, "both coins in the wallet's index", 60)
    joined = node.rpc("wallet.consolidate", [{"dry_run": False, "broadcast": True, "min_confirmations": 1}])
    assert joined["ok"] and joined["selected_inputs"] > 1, joined
    miner.wait(lambda: joined["txid"] in miner.rpc("getrawmempool"), "the joined coins at the other node")
    miner.mine(ELSEWHERE)
    follow(node, miner)
    shows(node, total - round(joined["fee"] * 10**8), 0, "its coins joined")


def converted(node, miner, index_upgrade):
    """Its wallet index is upgraded: no payment that is off the list is missed."""
    before, total = history(node), public(node)["total"]
    node.stop()
    upgrade_index(node, index_upgrade)
    node.start()
    node.rpc("wallet.unlock", [node.password, 3600])
    node.refresh_wallet_binding()
    follow(node, miner)
    shows(node, total, 0, "with the upgraded index")
    assert history(node) == before, (history(node), before)
    # As the app's Max button does: all but a fee estimate, so that nothing worth a change output is left.
    paid = node.rpc("wallet.sendtoaddress", [ELSEWHERE, (total - 250) / 10**8])["txid"]
    miner.wait(lambda: paid in miner.rpc("getrawmempool"), "a payment of the upgraded wallet at the other node")
    miner.mine(ELSEWHERE)
    follow(node, miner)
    shows(node, 0, 0, "paid with everything it had")


def two_devices(args, begin, case):
    first = begin(Node(args, "first"))
    words, mine = new_wallet(first)
    first.generate(4, mine)
    first.generate(FORK, ELSEWHERE)
    second = begin(Node(args, "second", [first], None, first))
    restored(second, first, words, args.index_upgrade)
    assert public(first) == public(second) == {"total": 4 * COIN, "spendable": 4 * COIN, "locked": 0}
    offline, online = (first, second) if case == "payment" else (second, first)
    reconnect(online, [])
    reconnect(offline, [])
    lost = offline.rpc("wallet.sendtoaddress", [ELSEWHERE, 350.0])["txid"]
    shows(offline, 4 * COIN, 4 * COIN, "its payment waits")
    online.rpc("wallet.sendtoaddress", [ELSEWHERE, 50.0])
    online.mine(ELSEWHERE)
    # The first device looks for the other one's change address only in a scan.
    change = 0 if offline is first else public(online)["total"] - 3 * COIN
    reconnect(offline, [online])
    follow(offline, online)
    shows(offline, 3 * COIN + change, 3 * COIN, "the other payment is 1 block deep")
    online.generate(DEEP - 2, ELSEWHERE)
    follow(offline, online)
    shows(offline, 3 * COIN + change, 3 * COIN, f"{DEEP - 1} blocks deep")
    time.sleep(1)
    shows(offline, 3 * COIN + change, 3 * COIN, "still")
    online.mine(ELSEWHERE)
    follow(offline, online)
    shows(offline, 3 * COIN + change, 0, f"{DEEP} blocks deep")
    pays_with_everything(offline, online, lost, 3 * COIN + change)
    # The first device has the older index: it finds the other one's change in a scan.
    assert first.rpc("wallet.rescanblockchain", [])["success"]
    offline.wait(lambda: public(offline) == public(online), "the same balance on both devices", 90)
    if case == "payment":
        joins_its_coins(first, second)
        converted(first, second, args.index_upgrade)


def rewards(args, begin):
    node = begin(Node(args, "node"))
    _, mine = new_wallet(node)
    node.generate(1, mine)
    node.generate(FORK, ELSEWHERE)
    other = begin(Node(args, "other", [node], None, node))
    follow(other, node)
    other.stop()
    reconnect(node, [])
    node.generate(DEEP + 10, mine)
    top = node.tip()[0]
    have = public(node)["spendable"]
    assert have > 5 * COIN, have
    lost = node.rpc("wallet.sendtoaddress", [ELSEWHERE, have / 10**8 - 1])["txid"]
    other.peers = []
    other.start()
    other.generate(DEEP + 20, OTHER_MINER)
    reconnect(node, [other])
    follow(node, other)
    # A change this deep pauses the node until its owner has looked at it.
    assert node.rpc("safemode.exit", {"confirm": True})["status"] == "exited"
    shows(node, COIN, COIN, "its rewards are gone, its first coin is there")
    other.generate(top + DEEP - 1 - other.tip()[0], OTHER_MINER)
    follow(node, other)
    time.sleep(1)
    shows(node, COIN, COIN, f"the replaced blocks are {DEEP - 1} blocks below")
    other.mine(OTHER_MINER)
    follow(node, other)
    shows(node, COIN, 0, f"{DEEP} blocks below")
    pays_with_everything(node, other, lost, COIN)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("index_upgrade", help="test_orchard_wallet_cycle_daemon, for its offline index upgrade")
    parser.add_argument("--case", choices=CASES, action="append")
    parser.add_argument("--keep", action="store_true", help="keep the node folders")
    args = parser.parse_args()
    for case in args.case or CASES:
        began = time.monotonic()
        with ExitStack() as stack:
            def begin(node):
                print(node.name, node.root, flush=True)
                if not args.keep:
                    stack.callback(shutil.rmtree, node.root)
                stack.callback(node.stop)
                node.start()
                return node
            if case == "rewards":
                rewards(args, begin)
            else:
                two_devices(args, begin, case)
        print(f"PASS {case}: the coins of a payment that cannot be mined are free again "
              f"({time.monotonic() - began:.0f} s)", flush=True)


if __name__ == "__main__":
    main()
