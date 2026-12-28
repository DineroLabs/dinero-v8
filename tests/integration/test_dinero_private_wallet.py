#!/usr/bin/env python3
"""One private balance across the switch to the Dinero pool: updates, payments, history and their undoing."""
import argparse
from contextlib import ExitStack
import shutil
import time

from test_dinero_migration_conservation import follow
from test_dinero_private_funding import FEE, FORK, Owner, balances, info, migrate, refused, \
    replace, request
from test_orchard_daemon_wallet_cycle import RpcError

if not __debug__:
    raise RuntimeError("Regtest assertions require unoptimized Python")

NOTES = [200000 + 1111 * n for n in range(9)]  # Two updates of at most eight notes.
TOTAL = sum(NOTES)
DUST = 5000  # Less than the fee of moving it.
MEMO = "danke für alles".encode().ljust(512, b"\0").hex()
PLACE = ("account_sequence", "account_digest", "account_revision", "captured_source_sequence",
         "captured_source_digest")


def balance(node, account):
    node.synced(account)
    view = node.rpc("wallet.orchard.getbalance", {"account": account})
    total, held, free = [view[f"{k}_una"] for k in ("confirmed", "reserved_confirmed", "unreserved_confirmed")]
    assert total == held + free, view
    return total, held, view["needs_update_una"], view["updating_una"]


def received(node, account, page=100):
    node.synced(account)
    rows, offset, later = [], 0, {}
    while offset is not None:
        view = node.rpc("wallet.orchard.listreceived", {"account": account, "offset": offset, "limit": page, **later})
        later = {"expected_revision": view["account_revision"]}
        assert len(view["received"]) == min(page, view["total_count"] - offset)
        rows += view["received"]
        offset = view["next_offset"]
    assert len(rows) == view["total_count"]
    assert [row["height"] for row in rows] == sorted(row["height"] for row in rows)
    return rows


def made(node, account):
    return [(row["kind"], row["height"], row["amount_una"], row["fee_una"], row["txid"])
            for row in node.synced(account)["dinero_transactions"]]


def mined_again(node, public):
    """Undone payments return by themselves, each only after the one whose change it spends is in a block."""
    for _ in range(600):
        if all(row[1] for row in made(node, 3)):
            return
        if node.rpc("getrawmempool"):
            node.mine(public)
        else:
            time.sleep(0.1)
    raise AssertionError(("an undone payment did not return", made(node, 3)))


def picture(node):
    """Everything that the wallet shows, except for where its scan stands."""
    result = {}
    for account in (3, 17):
        node.synced(account)
        view = {"received": received(node, account), "made": made(node, account), "info": info(node, account)}
        view["balance"] = {k: v for k, v in node.rpc("wallet.orchard.getbalance", {"account": account}).items()
                           if k not in PLACE}
        result[account] = view
    return result


def start(owner):
    assert owner.rpc("wallet.createhd", [owner.wallet, 12, "", owner.password])["success"]
    assert owner.rpc("wallet.unlock", [owner.password, 3600])["success"]
    owner.refresh_wallet_binding()
    public = owner.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    owner.generate(101, public)
    owner.mine(public)
    old = {a: owner.rpc("wallet.orchard.createaccount", {"account": a})["address"] for a in (3, 17)}
    assert all(a.startswith("rdinorch1") for a in old.values())
    return public, old


def first_addresses(node):
    listed = node.rpc("wallet.orchard.listaccounts", {})["accounts"]
    return {row["account"]: row["first_receive_address"] for row in listed}


def wallet(owner, miner):
    public, old = start(owner)
    owner.generate(FORK - 6 - owner.rpc("getblockcount"), public)
    for number, notes in enumerate((NOTES[:6], NOTES[6:]), 1):
        owner.synced(3)
        payments = [(old[3], v) for v in notes] + ([(old[17], DUST)] if number == 2 else [])
        owner.ready("shield", request(owner, 3, number, payments), check_restart=False)
        owner.mine(public)
    assert balance(owner, 3) == (TOTAL, 0, 0, 0) and balance(owner, 17) == (DUST, 0, 0, 0)
    assert len(received(owner, 3)) == 9 and not made(owner, 3)
    assert first_addresses(owner) == old
    early = info(owner, 3)
    assert not early["active"] and "quote" not in early
    owner.generate(FORK - 2 - owner.rpc("getblockcount"), public)
    assert owner.rpc("wallet.orchard.getnewaddress", {"account": 3})["address"].startswith("rdinorch1")
    owner.generate(1, public)
    follow(miner, owner, FORK - 1)

    # From here on the next block belongs to the Dinero pool.
    for account in (3, 17):
        owner.synced(account)
    new = {a: info(owner, a)["address"] for a in old}
    assert first_addresses(owner) == new and all(a.startswith("rdinsh1") for a in new.values())
    later = [owner.rpc("wallet.orchard.getnewaddress", {"account": 17})["address"] for _ in range(2)]
    created = owner.rpc("wallet.orchard.createaccount", {"account": 5})["address"]
    owner.synced(5)
    assert first_addresses(owner)[5] == created == info(owner, 5)["address"]
    given = [*new.values(), *later, created]
    assert len(set(given)) == 5 and all(a.startswith("rdinsh1") for a in given), given
    print("PASS every address handed out from the switch on is a new one", flush=True)
    for address in (old[3], new[3]):
        try:
            owner.rpc("wallet.sendtoaddress", [address, 1.0])
        except RpcError as error:
            assert "This is a private address" in error.rpc_message, error.rpc_message
        else:
            raise AssertionError("a public payment to a private address was accepted")
    keys = [owner.rpc("wallet.orchard.exportviewingkey", {"account": a, "reveals_all_payments": True}) for a in old]
    assert all(k["viewing_key"].startswith("rdinview1") and k["dinero_viewing_key"].startswith("rdinshview1") for k in keys)
    assert len({k[name] for k in keys for name in ("viewing_key", "dinero_viewing_key")}) == 4
    print("PASS a public payment to a private address is refused, and an auditor gets the keys of both", flush=True)

    # The button: updates follow each other without waiting for a block.
    assert balance(owner, 3) == (TOTAL, 0, TOTAL, 0) and balance(owner, 17) == (DUST, 0, 0, 0)
    offer = info(owner, 3)
    assert offer["updates"] == 2 and offer["too_small_una"] == 0, offer
    assert offer["total_receiving_una"] + offer["total_fee_una"] == TOTAL, offer
    # Dust stays part of the balance, but no update is offered for it.
    assert owner.rpc("wallet.orchard.getbalance", {"account": 17})["too_small_una"] == DUST
    none = info(owner, 17)
    assert none["updates"] == 0 and none["too_small_una"] == DUST and "quote" not in none, none
    sent, held = [], 0
    while "quote" in info(owner, 3):
        txid, quote = migrate(owner, 3)
        assert owner.rpc("wallet.orchard.migrate", {"account": 3, "quote": quote["quote"]})["txid"] == txid
        held += quote["receiving_una"] + quote["fee_una"]
        assert balance(owner, 3) == (TOTAL, held, TOTAL - held, held)
        sent.append(("update", None, quote["receiving_una"], quote["fee_una"], txid))
        assert sorted(made(owner, 3)) == sorted(sent)
    private = offer["total_receiving_una"]
    assert len(sent) == 2 and held == TOTAL and sum(row[2] for row in sent) == private
    left = info(owner, 3)
    assert left["updates"] == 0 == left["available_una"] and left["orchard_balance_una"] == TOTAL
    assert sorted(owner.rpc("getrawmempool")) == sorted(row[4] for row in sent)
    block = owner.mine(public)
    assert owner.rpc("getrawmempool") == [] and balance(owner, 3) == (private, 0, 0, 0)
    mined = [(kind, FORK, *rest) for kind, _, *rest in sent]
    assert sorted(made(owner, 3)) == sorted(mined)
    rows = received(owner, 3, page=5)
    assert [row["scope"] for row in rows] == ["external"] * 9 + ["internal"] * 2
    assert sorted(row["amount_una"] for row in rows[9:]) == sorted(row[2] for row in sent)
    assert all(row["block_hash"] == block and row["height"] == FORK for row in rows[9:])
    print("PASS two updates in a row moved everything, and the balance only ever lost their fees", flush=True)

    # A payment with a message, to a later address of the other account.
    review = {"account": 3, "address": later[1], "amount_una": 700000, "memo_hex": MEMO}
    assert "quote" in owner.rpc("wallet.orchard.dineropaymentinfo", {**review, "amount_una": private - FEE})
    most = owner.rpc("wallet.orchard.dineropaymentinfo", review)["largest_payment_una"]
    for amount, possible in ((most, True), (most + 1, False)):
        view = owner.rpc("wallet.orchard.dineropaymentinfo", {**review, "amount_una": amount})
        assert ("quote" in view) == possible and (not possible or view["change_una"] == 0), view
    text = refused(owner, "wallet.orchard.dineropaymentinfo", {**review, "address": old[17]}, "old_private_address")
    assert "rdinorch1" in text and "rdinsh1" in text, text
    offer = owner.rpc("wallet.orchard.dineropaymentinfo", review)
    reviewed = {**review, "quote": offer["quote"]}
    for changed in ({"memo_hex": "00"}, {"amount_una": 700001}, {"address": later[0]}):
        try:
            owner.rpc("wallet.orchard.senddinero", {**reviewed, **changed})
            raise AssertionError(f"sent something that was not reviewed: {changed}")
        except RpcError as error:
            assert "changed" in error.rpc_message, error.rpc_message
    paid = owner.rpc("wallet.orchard.senddinero", reviewed)["txid"]
    assert owner.rpc("wallet.orchard.senddinero", reviewed)["txid"] == paid
    total, held, needs, updating = balance(owner, 3)
    assert (total, needs, updating) == (private, 0, 0) and held >= 700000 + offer["fee_una"]
    assert info(owner, 3)["waiting_una"] == held and info(owner, 3)["available_una"] == private - held
    assert made(owner, 3)[-1] == ("payment", None, 700000, offer["fee_una"], paid)
    assert not made(owner, 17)
    second = owner.mine(public)
    left = private - 700000 - offer["fee_una"]
    assert balance(owner, 3) == (left, 0, 0, 0) and balance(owner, 17) == (700000 + DUST, 0, 0, 0)
    row, = received(owner, 17)[1:]
    assert (row["txid"], row["scope"], row["amount_una"], row["memo_hex"], row["height"], row["block_hash"]) == \
        (paid, "external", 700000, MEMO, FORK + 1, second), row
    change = received(owner, 3)[11:]
    assert [(row["scope"], row["memo_hex"]) for row in change] == [("internal", "00" * 512)]
    assert owner.rpc("wallet.orchard.senddinero", reviewed) ["confirmed"] is True
    print("PASS a payment carries its message, and only what was reviewed is sent", flush=True)

    # Private coins back to a public address.
    away = {"account": 3, "address": public, "amount_una": 300000}
    offer = owner.rpc("wallet.orchard.withdrawalinfo", away)
    out = owner.rpc("wallet.orchard.withdraw", {**away, "quote": offer["quote"]})["txid"]
    third = owner.mine(public)
    left -= 300000 + offer["fee_una"]
    assert balance(owner, 3) == (left, 0, 0, 0) and balances(owner, 3) == (0, left)
    history = made(owner, 3)
    assert history[-1] == ("withdrawal", FORK + 2, 300000, offer["fee_una"], out) and len(history) == 4
    follow(miner, owner, FORK + 2)

    # A wallet that was locked reads the pool anew and shows the same.
    seen = picture(owner)
    assert owner.rpc("wallet.lock")["success"]
    try:
        owner.rpc("wallet.orchard.getbalance", {"account": 3})
        raise AssertionError("a locked wallet showed its private balance")
    except RpcError:
        pass
    assert owner.rpc("wallet.unlock", [owner.password, 3600])["success"]
    assert picture(owner) == seen

    # Blocks are undone and mined again under a wallet that remembers its scan:
    # first the withdrawal, then everything from the switch on.
    replace(owner, miner, third, 2)
    mined_again(owner, public)
    assert made(owner, 3)[:3] == history[:3] and balance(owner, 3) == (left, 0, 0, 0)
    replace(owner, miner, block, 5)
    mined_again(owner, public)
    assert owner.rpc("getrawmempool") == []
    assert [balance(owner, a) for a in (3, 17)] == [(left, 0, 0, 0), (700000 + DUST, 0, 0, 0)]
    assert sorted(row[4] for row in made(owner, 3)) == sorted(row[4] for row in history)
    seen = picture(owner)
    owner.restart()
    assert picture(owner) == seen
    print("PASS undone blocks, a restart and a locked wallet leave the same balance and history", flush=True)


def floor(owner, miner):
    """Public DIN enters the pool for exactly the smallest fee that nodes relay."""
    public, _ = start(owner)
    owner.generate(FORK - 1 - owner.rpc("getblockcount"), public)
    owner.synced(3)
    address = info(owner, 3)["address"]

    def deposit(number, fee):
        return {**request(owner, 3, number, [(address, 90000)]), "fee_una": fee}
    size = owner.rpc("wallet.getrawtransaction", [owner.ready("shield", deposit(1, FEE), check_restart=False), True])
    least = size["vsize"]
    assert least < size["size"] == len(size["hex"]) // 2  # The signatures count for a quarter.
    owner.mine(public)
    refused(owner, "wallet.orchard.queueshield", deposit(2, least - 1), "fee_below_minimum")
    exact = owner.ready("shield", deposit(2, least), check_restart=False)
    assert owner.rpc("getrawmempool") == [exact]
    owner.mine(public)
    follow(miner, owner, owner.rpc("getblockcount"))
    assert balance(owner, 3) == (180000, 0, 0, 0)
    print("PASS a deposit at exactly the smallest fee is relayed and mined; one unit less is refused", flush=True)


def lost(owner, miner):
    """A chain switch takes away the state that a waiting payment was made from.

    The payment proves its coins against the notes in the last block. When that
    block is undone, it cannot be mined until the same notes are back."""
    public, old = start(owner)
    owner.ready("shield", request(owner, 3, 1, [(old[3], 900000)]), check_restart=False)
    owner.mine(public)
    owner.generate(FORK - 1 - owner.rpc("getblockcount"), public)
    _, quote = migrate(owner, 3)
    owner.mine(public)
    have = 900000 - quote["fee_una"]
    target = info(owner, 17)["address"]

    def pay(amount):
        owner.synced(3)
        review = {"account": 3, "address": target, "amount_una": amount}
        offer = owner.rpc("wallet.orchard.dineropaymentinfo", review)
        return owner.rpc("wallet.orchard.senddinero", {**review, "quote": offer["quote"]})["txid"], offer["fee_una"]

    def switch(number, amount):
        """A deposit is mined, a payment made on top, and the block replaced by two without the deposit."""
        height = owner.rpc("getblockcount")
        follow(miner, owner, height)
        deposit = owner.ready("shield", request(owner, 17, number, [(target, 90000)]), check_restart=False)
        block = owner.mine(public)
        assert owner.rpc("getblock", [block, 1])["tx"][1:] == [deposit]
        payment, fee = pay(amount)
        assert owner.rpc("getrawmempool") == [payment] and balance(owner, 3)[1] == have
        owner.rpc("blockchain.invalidateblock", [block])
        for _ in range(2):
            miner.mine(public)
        follow(owner, miner, height + 2)
        # The waiting payment must not keep the undone deposit out.
        owner.wait(lambda: sorted(owner.rpc("getrawmempool")) == sorted([deposit, payment]), "the deposit's return")
        assert balance(owner, 3) == (have, have, 0, 0)
        return deposit, payment, fee

    deposit, payment, fee = switch(2, 100000)
    assert owner.rpc("getblock", [owner.mine(public), 1])["tx"][1:] == [deposit]
    # The node looks at it again within about a second of the block.
    owner.wait(lambda: owner.rpc("mining.getjob", {"address": public})["total_fees_una"] > 0, "the payment can be mined")
    assert owner.rpc("getblock", [owner.mine(public), 1])["tx"][1:] == [payment]
    have -= 100000 + fee
    assert balance(owner, 3) == (have, 0, 0, 0) and owner.rpc("getrawmempool") == []
    print("PASS a payment waits through a chain switch and is mined after the notes that it needs", flush=True)

    # The node drops it six blocks after the first look that finds it unusable.
    # That look can come before or after the two blocks of the switch.
    deposit, payment, _ = switch(3, 150000)
    for _ in range(3):
        miner.mine(public)
    follow(owner, miner, miner.rpc("getblockcount"))
    time.sleep(3)  # The node looks once a second.
    assert payment in owner.rpc("getrawmempool")
    for _ in range(3):
        miner.mine(public)
    follow(owner, miner, miner.rpc("getblockcount"))
    owner.wait(lambda: owner.rpc("getrawmempool") == [deposit], "the end of the lost payment")
    assert balance(owner, 3) == (have, 0, 0, 0)
    assert payment not in [row[4] for row in made(owner, 3)]
    again, fee = pay(150000)
    assert sorted(owner.rpc("getblock", [owner.mine(public), 1])["tx"][1:]) == sorted([deposit, again])
    have -= 150000 + fee
    assert balance(owner, 3) == (have, 0, 0, 0)
    assert balance(owner, 17) == (100000 + 150000 + 2 * 90000, 0, 0, 0)
    print("PASS a payment that lost its notes for good gives its coins back, and they can be spent", flush=True)


def undone(owner, miner):
    """Two payments in a row are undone. They stay the owner's payments, and their coins stay in use."""
    public, old = start(owner)
    owner.ready("shield", request(owner, 3, 1, [(old[3], 900000)]), check_restart=False)
    owner.mine(public)
    owner.generate(FORK - 1 - owner.rpc("getblockcount"), public)
    _, quote = migrate(owner, 3)
    owner.mine(public)
    have = 900000 - quote["fee_una"]  # One coin, so the second payment spends the change of the first.
    target = info(owner, 17)["address"]

    def review(amount):
        return {"account": 3, "address": target, "amount_una": amount}
    paid, blocks, fees = [], [], 0
    for amount in (100000, 200000):
        owner.synced(3)
        offer = owner.rpc("wallet.orchard.dineropaymentinfo", review(amount))
        paid.append(owner.rpc("wallet.orchard.senddinero", {**review(amount), "quote": offer["quote"]})["txid"])
        fees += offer["fee_una"]
        blocks.append(owner.mine(public))
        assert owner.rpc("getblock", [blocks[-1], 1])["tx"][1:] == paid[-1:]

    def waits(count):
        """The last COUNT payments are shown as waiting, and none of their coins is offered again."""
        owner.synced(3)
        view = owner.rpc("wallet.orchard.dineropaymentinfo", review(50000))
        assert "quote" not in view and view["available_una"] == 0, view
        rows = {row[4]: (row[2], row[1] is None) for row in made(owner, 3)[1:]}
        assert rows == {txid: (100000 * (place + 1), place >= 2 - count) for place, txid in enumerate(paid)}, rows
    owner.rpc("blockchain.invalidateblock", [blocks[0]])
    looks = 0
    while owner.rpc("getrawmempool") != paid[:1]:
        waits(2)
        looks += 1
        assert looks < 200, "the first payment did not return"
    waits(2)
    assert owner.rpc("getblock", [owner.mine(public), 1])["tx"][1:] == paid[:1]
    while owner.rpc("getrawmempool") != paid[1:]:
        waits(1)
        looks += 1
        assert looks < 400, "the second payment did not return"
    waits(1)
    assert owner.rpc("getblock", [owner.mine(public), 1])["tx"][1:] == paid[1:]
    assert balance(owner, 3) == (have - 300000 - fees, 0, 0, 0) and balance(owner, 17) == (300000, 0, 0, 0)
    print(f"PASS undone payments keep their coins and their place in the list until they are mined again ({looks} looks)", flush=True)


CASES = {"wallet": wallet, "floor": floor, "lost": lost, "undone": undone}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("--case", choices=CASES, action="append")
    args = parser.parse_args()
    for case in args.case or CASES:
        with ExitStack() as stack:
            owner, miner = [Owner(args.daemon, args.storage_migrator) for _ in range(2)]
            for node in (owner, miner):
                stack.callback(shutil.rmtree, node.root)
                stack.callback(node.stop)
                node.start()
            CASES[case](owner, miner)


if __name__ == "__main__":
    main()
