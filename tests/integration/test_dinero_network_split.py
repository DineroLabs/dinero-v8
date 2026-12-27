#!/usr/bin/env python3
"""The network splits just before the switch to the Dinero pool and joins again after it.

WALLET and MINER are connected and mine the last old private payments, then the
first ones of the new pool. RIVAL was cut off before all of them and has more
work. When it comes back, both nodes undo the switch and everything around it.
Old payments can then never be mined again: their coins must return.
"""
import argparse
from contextlib import ExitStack
import shutil

from test_dinero_migration_conservation import read_reserve
from test_dinero_private_funding import FEE, FORK, info, migrate, operations, request, request_id
from test_dinero_private_wallet import balance, made
from test_dinero_unupgraded_miner import PeerNode

if not __debug__:
    raise RuntimeError("Regtest assertions require unoptimized Python")

COINS, LATE_DEPOSIT, LATE_PAYMENT = 400000, 260000, 150000
SPLIT = FORK - 4


def same_tip(leader, *nodes, seconds=120):
    want = leader.tip()
    for node in nodes:
        node.wait(lambda: node.tip() == want, f"{node.name} at {want} ({node.tip()})", seconds)


def public_total(node):
    return round(node.rpc("wallet.getbalance")["total"] * 100_000_000)


def run(wallet, miner, rival):
    for node in (wallet, rival):
        assert node.rpc("wallet.createhd", [node.wallet, 12, "", node.password])["success"]
        assert node.rpc("wallet.unlock", [node.password, 3600])["success"]
        node.refresh_wallet_binding()
    public = wallet.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    other = rival.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    wallet.generate(3, public)
    wallet.generate(98, other)
    wallet.mine(other)
    old = {a: wallet.rpc("wallet.orchard.createaccount", {"account": a})["address"] for a in (3, 17)}
    wallet.synced(3)
    wallet.ready("shield", request(wallet, 3, 1, [(old[3], COINS)]), check_restart=False)
    while wallet.rpc("getblockcount") < SPLIT:
        wallet.mine(other)
    same_tip(wallet, miner, rival)
    before = public_total(wallet)
    rival.stop()
    rival.peers = []
    rival.start()
    assert rival.tip() == wallet.tip()

    # One side: a last old deposit, a last old payment, then the new pool.
    deposit = wallet.ready("shield", request(wallet, 17, 2, [(old[17], LATE_DEPOSIT)]), check_restart=False)
    wallet.mine(other)
    wallet.synced(3)
    payment = wallet.ready("spend", request(wallet, 3, 3, [(old[17], LATE_PAYMENT)], []), check_restart=False)
    block = wallet.mine(other)
    assert payment in wallet.rpc("getblock", [block, 1])["tx"]
    while wallet.rpc("getblockcount") < FORK - 1:
        wallet.mine(other)
    kept = COINS - LATE_PAYMENT - FEE
    assert balance(wallet, 3)[0] == kept and balance(wallet, 17)[0] == LATE_DEPOSIT + LATE_PAYMENT
    updates = [migrate(wallet, a)[0] for a in (3, 17)]
    block = wallet.mine(other)
    assert sorted(wallet.rpc("getblock", [block, 1])["tx"][1:]) == sorted(updates)
    wallet.synced(3)
    fresh = wallet.ready("shield", request(wallet, 3, 4, [(info(wallet, 3)["address"], 70000)]), check_restart=False)
    block = wallet.mine(other)
    assert fresh in wallet.rpc("getblock", [block, 1])["tx"]
    same_tip(wallet, miner)
    assert balance(wallet, 3)[2:] == (0, 0) and balance(wallet, 17)[2:] == (0, 0)
    print("PASS one side of the split crossed the switch with old and new payments", flush=True)

    # The other side has more work and none of them.
    for _ in range(FORK + 4 - SPLIT):
        rival.rpc("generatetoaddress", [1, other])
    assert rival.rpc("getblockcount") == FORK + 4 > wallet.rpc("getblockcount")
    rival.stop()
    rival.peers = [wallet, miner]
    rival.start()
    same_tip(rival, wallet, miner)
    print("PASS both nodes undid the switch and follow the longer side", flush=True)

    # The new deposit waits again. The old deposit and payment cannot, and so
    # neither can the updates that moved the coins they had made.
    miner.wait(lambda: miner.rpc("getrawmempool") == [fresh], f"only the new deposit ({miner.rpc('getrawmempool')})")
    assert set(wallet.rpc("getrawmempool")) <= {fresh}
    while wallet.rpc("getblockcount") < FORK + 10:
        miner.mine(other)
        same_tip(miner, wallet, rival)
    assert balance(wallet, 3) == (COINS + 70000, 0, COINS, 0) and balance(wallet, 17) == (0, 0, 0, 0)
    # The updates stay listed for six blocks after the node last tried them. On
    # a busy machine that try can come a few blocks after the switch back.
    for _ in range(4):
        if not made(wallet, 3) and not made(wallet, 17):
            break
        miner.mine(other)
        same_tip(miner, wallet, rival)
    assert not made(wallet, 3) and not made(wallet, 17)
    assert list(operations(wallet, 3)) == [request_id(1), request_id(4)] and not operations(wallet, 17)
    gone = [[(e["operation_id"], e["txid"]) for e in wallet.synced(a)["expired"]] for a in (3, 17)]
    assert gone == [[(request_id(3), payment)], [(request_id(2), deposit)]], gone
    assert public_total(wallet) == before - 70000 - FEE, public_total(wallet)
    print("PASS every old coin is back, and the new deposit was mined again", flush=True)

    # One update and one payment later nothing is left behind.
    update, quote = migrate(wallet, 3)
    miner.wait(lambda: update in miner.rpc("getrawmempool"), "the update at the miner")
    miner.mine(other)
    same_tip(miner, wallet, rival)
    private = COINS + 70000 - quote["fee_una"]
    assert balance(wallet, 3) == (private, 0, 0, 0)
    away = {"account": 3, "address": info(wallet, 17)["address"], "amount_una": private - 20000}
    wallet.synced(3)
    offer = wallet.rpc("wallet.orchard.dineropaymentinfo", away)
    paid = wallet.rpc("wallet.orchard.senddinero", {**away, "quote": offer["quote"]})["txid"]
    miner.wait(lambda: paid in miner.rpc("getrawmempool"), "the payment at the miner")
    miner.mine(other)
    same_tip(miner, wallet, rival)
    left = [(20000 - offer["fee_una"], 0, 0, 0), (private - 20000, 0, 0, 0)]
    assert [balance(wallet, a) for a in (3, 17)] == left
    height, tip = wallet.tip()
    assert len({read_reserve(node, height, tip) for node in (wallet, miner, rival)}) == 1
    wallet.restart()
    assert [balance(wallet, a) for a in (3, 17)] == left
    print("PASS all of it was updated and paid on, and the three nodes agree on the pool", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("--keep", action="store_true", help="keep the node folders")
    args = parser.parse_args()
    def node(name, *peers):
        return PeerNode(args.daemon, args.storage_migrator, name, peers, ["--dinero-light-regtest"])
    wallet = node("wallet")
    miner, rival = node("miner", wallet), node("rival", wallet)
    with ExitStack() as stack:
        for one in (wallet, miner, rival):
            print(one.name, one.root, flush=True)
            if not args.keep:
                stack.callback(shutil.rmtree, one.root)
            stack.callback(one.stop)
            one.start()
        run(wallet, miner, rival)


if __name__ == "__main__":
    main()
