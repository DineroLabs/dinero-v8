#!/usr/bin/env python3
"""Reconcile controlled notes, public fees, coinbase and two independent regtest chainstates."""
import argparse
from contextlib import ExitStack
from decimal import Decimal
from hashlib import sha256
import json
from pathlib import Path
import shutil
import struct
import tempfile

from test_dinero_private_migration import ForkNode, public_frame


if not __debug__:
    raise RuntimeError("Regtest audit assertions require unoptimized Python")


class CatalogNode(ForkNode):
    def start(self, extra=()):
        super().start(["--dinero-light-regtest", *extra])


def read_reserve(node, height, tip):
    # The compact v6 container omits transparent coin rows. Check its framing
    # and identity before reading the stored state at the start of its ORCH section.
    with tempfile.TemporaryDirectory(dir=node.root) as tmp:
        path = Path(tmp) / "reserve.snapshot"
        export = node.rpc("blockchain.dumptxoutset", [str(path), "compact"])
        assert export["base_height"] == height and export["coins_written"] == 0
        data = path.read_bytes()
    assert sha256(data[:-32]).digest() == data[-32:]
    header = struct.Struct("<II32sIQQQ")
    magic, version, block, base, coins, _, reserved = header.unpack_from(data)
    assert (magic, version, base, coins, reserved) == (0x4F545855, 6, height, 0, 0)
    assert block[::-1].hex() == tip
    size, = struct.unpack_from("<Q", data, header.size)
    section = memoryview(data)[header.size + 8:-32]
    assert len(section) == size
    tag, version, profile, base, selected, _, balance = struct.unpack_from("<4sIBI32s32sQ", section)
    assert (tag, version, profile, base, selected) == (b"ORCH", 1, 2, height, block)
    return balance


def follow(observer, owner, height):
    for h in range(observer.rpc("getblockcount") + 1, height + 1):
        block = owner.rpc("getblockhash", [h])
        assert observer.rpc("submitblock", [owner.rpc("getblock", [block, 0])]) == {}
    assert observer.rpc("getbestblockhash") == owner.rpc("getbestblockhash")


def write_public_blocks(node, path, last_height, known_tips):
    with path.open("x") as stream:
        for height in range(1, last_height + 1):
            block = known_tips.get(height) or node.rpc("getblockhash", [height])
            raw = node.rpc("getblock", [block, 0])
            stream.write(json.dumps(dict(height=height, block=block, hex=raw)) + "\n")


def coinbase_amount(node, block):
    txid = node.rpc("getblock", [block, 1])["tx"][0]
    coinbase = node.rpc("wallet.getrawtransaction", [txid, True])
    assert coinbase["txid"] == txid and all(not v["amount_hidden"] for v in coinbase["vout"])
    # The transparent decoder displays DIN with eight decimal places.
    amount = sum(Decimal(str(v["value"])) for v in coinbase["vout"]) * 100_000_000
    assert amount == amount.to_integral_value()
    return int(amount)


def run(owner, observer):
    owner.rpc("wallet.createhd", [owner.wallet, 12, "", owner.password])
    assert owner.rpc("wallet.unlock", [owner.password, 3600])["success"]
    owner.refresh_wallet_binding()
    miner = owner.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    owner.generate(101, miner)
    owner.mine(miner)
    accounts = (3, 17)
    funds = ((215000, 215123), (731789,))
    total = sum(map(sum, funds))
    outputs = []
    for account, values in zip(accounts, funds):
        address = owner.rpc("wallet.orchard.createaccount", {"account": account})["address"]
        owner.synced(account)
        outputs.extend({"address": address, "amount_una": v} for v in values)
    funding = owner.operation(3, "a8" + "00" * 31, outputs)
    funding["fee_una"] = 50000
    owner.ready("shield", funding)
    while owner.rpc("getblockcount") < 119:
        owner.mine(miner)
    follow(observer, owner, 119)
    assert owner.pow_profile == observer.pow_profile
    initial_subsidy = coinbase_amount(observer, observer.rpc("getbestblockhash"))
    rows, migrations = [], []

    def balances():
        result = []
        for a in accounts:
            owner.synced(a)
            info = owner.rpc("wallet.orchard.migrationinfo", {"account": a})
            result.append((info["orchard_balance_una"], info["dinero_balance_una"]))
        return result

    def checkpoint(event, height, expected, block_fee, payout=0):
        tip = owner.rpc("getbestblockhash")
        assert observer.rpc("getbestblockhash") == tip
        notes = balances()
        owner_reserve = read_reserve(owner, height, tip)
        observer_reserve = read_reserve(observer, height, tip)
        assert sum(map(sum, notes)) == owner_reserve == observer_reserve == expected, (
            event, notes, owner_reserve, observer_reserve, expected)
        reward = coinbase_amount(observer, tip)
        assert reward == initial_subsidy + block_fee, (event, reward, initial_subsidy, block_fee)
        rows.append(dict(event=event, height=height, block=tip, owner_reserve_una=owner_reserve,
                         observer_reserve_una=observer_reserve, controlled_notes_una=notes,
                         block_fee_una=block_fee, block_subsidy_una=initial_subsidy,
                         coinbase_una=reward, payout_una=payout))
        print(f"PASS {event} at {height}: both reserves {expected}, miner fees {block_fee}", flush=True)

    starting = [(sum(values), 0) for values in funds]
    assert balances() == starting
    checkpoint("funded", 119, total, 0)
    expected = total
    for height, account, values in zip((120, 121), accounts, funds):
        quote = owner.rpc("wallet.orchard.migrationinfo", {"account": account})
        fee = quote["fee_una"]
        assert quote["receiving_una"] == sum(values) - fee
        submitted = owner.rpc("wallet.orchard.migrate", {"account": account, "quote": quote["quote"]})
        assert submitted["admitted"]
        txid = submitted["txid"]
        block = owner.mine(miner)
        follow(observer, owner, height)
        assert observer.rpc("getblock", [block, 1])["tx"][1:] == [txid]
        raw = public_frame(observer, txid, fee)
        expected -= fee
        assert balances()[accounts.index(account)] == (0, sum(values) - fee)
        migrations.append(dict(height=height, txid=txid, bytes=len(raw), fee_una=fee,
                               fixture_debit_una=sum(values), fixture_credit_una=quote["receiving_una"]))
        checkpoint(f"migration-{account}", height, expected, fee)
    assert (migrations[0]["bytes"], migrations[0]["fee_una"]) == (migrations[1]["bytes"], migrations[1]["fee_una"])

    receiver = owner.rpc("wallet.orchard.migrationinfo", {"account": 17})["address"]
    before = balances()
    payment = {"account": 3, "address": receiver, "amount_una": 100000}
    quote = owner.rpc("wallet.orchard.dineropaymentinfo", payment)
    payment_fee = quote["fee_una"]
    sent = owner.rpc("wallet.orchard.senddinero", {**payment, "quote": quote["quote"]})
    assert sent["admitted"]
    pay_block = owner.mine(miner)
    follow(observer, owner, 122)
    assert observer.rpc("getblock", [pay_block, 1])["tx"][1:] == [sent["txid"]]
    assert balances() == [(0, before[0][1] - payment["amount_una"] - payment_fee),
                          (0, before[1][1] + payment["amount_una"])]
    expected -= payment_fee
    checkpoint("shielded-payment", 122, expected, payment_fee)

    amount = 60000
    payout = {"account": 3, "address": miner, "amount_una": amount}
    before = balances()
    quote = owner.rpc("wallet.orchard.withdrawalinfo", payout)
    withdrawal_fee = quote["fee_una"]
    sent = owner.rpc("wallet.orchard.withdraw", {**payout, "quote": quote["quote"]})
    assert sent["admitted"]
    withdrawal_block = owner.mine(miner)
    follow(observer, owner, 123)
    assert observer.rpc("getblock", [withdrawal_block, 1])["tx"][1:] == [sent["txid"]]
    coin = observer.rpc("gettxout", [sent["txid"], 0])
    assert coin["value_una"] == amount and coin["height"] == 123 and not coin["coinbase"]
    expected -= amount + withdrawal_fee
    assert balances() == [(0, before[0][1] - amount - withdrawal_fee), before[1]]
    checkpoint("transparent-withdrawal", 123, expected, withdrawal_fee, amount)
    assert total == expected + amount + sum(m["fee_una"] for m in migrations) + payment_fee + withdrawal_fee

    owner.restart(accounts=accounts)
    checkpoint("restart", 123, expected, withdrawal_fee, amount)
    first_block = rows[1]["block"]
    for node in (observer, owner):
        node.rpc("blockchain.invalidateblock", [first_block])
        assert node.rpc("getblockcount") == 119
        assert not node.rpc("gettxout", [sent["txid"], 0])
    assert balances() == starting
    checkpoint("disconnect-four-blocks", 119, total, 0)
    return dict(network="regtest", pow_profile=owner.pow_profile, units="una",
                funding_una=total, migrations=migrations, checkpoints=rows)


def main():
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument("daemon")
    args.add_argument("storage_migrator")
    args.add_argument("--report", type=Path)
    args.add_argument("--public-blocks", type=Path, help="export the validated regtest blocks for independent replay")
    args = args.parse_args()
    with ExitStack() as stack:
        owner, observer = [CatalogNode(args.daemon, args.storage_migrator) for _ in range(2)]
        for node in (owner, observer):
            stack.callback(shutil.rmtree, node.root)
            stack.callback(node.stop)
            node.start()
        result = run(owner, observer)
        if args.public_blocks:
            tips = {row["height"]: row["block"] for row in result["checkpoints"]}
            write_public_blocks(observer, args.public_blocks, 123, tips)
    if args.report:
        args.report.write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
