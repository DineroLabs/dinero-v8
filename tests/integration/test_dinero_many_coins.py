#!/usr/bin/env python3
"""A miner's wallet with more coins than one payment can take.

A block with a transaction above 100,000 bytes is invalid. That is about 930
ordinary coins, or 18 quantum-safe ones. The wallet may never keep a larger
payment: it would wait for good, and hold its coins. "Max" on the app's Send
page offers what fits, and a second payment takes the rest.
"""
import argparse
from contextlib import ExitStack
import shutil

from test_dinero_private_funding import FORK
from test_dinero_restored_wallet import Node, upgrade_index
from test_dinero_two_devices import COIN, ELSEWHERE, new_wallet, public
from test_orchard_daemon_wallet_cycle import RpcError

if not __debug__:
    raise RuntimeError("Regtest assertions require unoptimized Python")

REWARDS, QUANTUM_SAFE, FIT, FIT_QUANTUM_SAFE = 960, 20, 924, 18


def offered(node):
    """What the app offers (qt/src/sendmaxpolicy.h) at 1 una/vB: the amount, and how many coins of each kind."""
    kinds = [], []
    for coin in node.rpc("wallet.listunspent", []):
        if coin["safe"] and coin["is_mature"] and not coin["locked"]:
            kinds[coin["scriptPubKey"].startswith("5320")].append(coin["amount_una"])
    ordinary, safe = (sorted(kind, reverse=True) for kind in kinds)
    best = 0, 0, 0
    for q in range(len(safe) + 1):
        room = (99000 - 102 - q * 5315) // 107
        if room < 0:
            break
        count = min(room, len(ordinary))
        best = max(best, (sum(ordinary[:count]) + sum(safe[:q]), count, q), key=lambda choice: choice[0])
    total, count, q = best
    size = ((10 + 2 * (count + q > 252) + 41 * (count + q) + 86) * 4 + 2 + 66 * count + 5274 * q + 3) // 4
    return total - size, count, q, len(ordinary) + len(safe)


def refused(node, amount, reason):
    before, kept = public(node), node.rpc("wallet.listpendingpayments", [])["payments"]
    try:
        answer = node.rpc("wallet.sendtoaddress", [ELSEWHERE, amount / 10**8, 1])
    except RpcError as error:
        assert reason in error.rpc_message, error.rpc_message
    else:
        raise AssertionError(("not refused", answer))
    assert node.rpc("wallet.listpendingpayments", [])["payments"] == kept, "the refused payment was kept"
    assert public(node) == before and before["locked"] == 0, (public(node), before)


def pays(node, amount, coins):
    before = public(node)
    sent = node.rpc("wallet.sendtoaddress", [ELSEWHERE, amount / 10**8, 1])
    assert sent["accepted"] and sent["inputs"] == coins, (sent["accepted"], sent["inputs"], coins)
    size = node.rpc("getrawtransaction", [sent["txid"], True])["size"]
    assert size <= 100000, size
    node.mine(ELSEWHERE)
    assert public(node)["total"] == before["total"] - amount - sent["fee_paid_una"], (public(node), before, amount)
    print(f"{coins} coins paid {amount / 10**8:.8f} DIN in {size} bytes", flush=True)


def run(args, node):
    _, mine = new_wallet(node)
    quantum_safe = node.rpc("wallet.getnewaddress", ["p2mr", "regtest"])["address"]
    for _ in range(REWARDS // 60):
        node.generate(60, mine)
    node.generate(FORK, ELSEWHERE)
    for _ in range(QUANTUM_SAFE):
        node.rpc("wallet.sendtoaddress", [quantum_safe, 10.0])
    node.mine(ELSEWHERE)
    node.wait(lambda: public(node)["locked"] == 0, "all coins free", 60)

    amount, count, safe, have = offered(node)
    assert (count, safe, have) == (FIT, 0, REWARDS + QUANTUM_SAFE), (count, safe, have)
    refused(node, amount + 1, f"The most that can be sent at once is {amount // 10**8}.{amount % 10**8:08d} DIN")
    refused(node, public(node)["total"] - 200000, "Too many coins for one payment")
    pays(node, amount, FIT)

    # The rest: few ordinary coins, and more quantum-safe ones than fit.
    joined = node.rpc("wallet.consolidate", [{"address_type": "p2mr", "dry_run": False, "broadcast": True, "min_confirmations": 1}])
    assert joined["ok"] and joined["selected_inputs"] == FIT_QUANTUM_SAFE, joined
    node.mine(ELSEWHERE)
    print(f"{FIT_QUANTUM_SAFE} quantum-safe coins joined", flush=True)

    # The same on the newer wallet index: Max takes what is there.
    node.stop()
    upgrade_index(node, args.index_upgrade)
    node.start()
    node.rpc("wallet.unlock", [node.password, 3600])
    node.refresh_wallet_binding()
    node.wait(lambda: public(node)["total"] > 0, "the balance with the upgraded index", 60)
    amount, count, safe, have = offered(node)
    assert safe == QUANTUM_SAFE - FIT_QUANTUM_SAFE + 1 and count + safe == have, (count, safe, have)
    refused(node, amount + 1, "Insufficient")
    pays(node, amount, have)
    assert public(node)["total"] == 0, public(node)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("index_upgrade", help="test_orchard_wallet_cycle_daemon, for its offline index upgrade")
    parser.add_argument("--keep", action="store_true", help="keep the node folder")
    args = parser.parse_args()
    node = Node(args, "miner")
    print(node.name, node.root, flush=True)
    with ExitStack() as stack:
        stack.callback(node.stop)
        node.start()
        run(args, node)
    if not args.keep:
        shutil.rmtree(node.root)
    print("PASS a wallet with more coins than one payment can take")


if __name__ == "__main__":
    main()
