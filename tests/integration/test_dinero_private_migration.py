#!/usr/bin/env python3
"""Fund two historical Orchard accounts on real dinerod and cross the private fork."""

import argparse
import hashlib
import os
import re
import subprocess
import shutil
import signal
import struct
import sys
import time
from urllib.error import URLError
from pathlib import Path
from test_orchard_daemon_wallet_cycle import Node, RpcError

sys.path.insert(
    0, str(Path(__file__).resolve().parents[2] / "rust/shielded_fork/tests")
)
from check_wire import HEADER, leg


class ForkNode(Node):
    def start(self, extra=()):
        super().start(
            ["--regtest-enforce-pow", "--consensus-sixty-second-height=1", *extra]
        )

    def check_profile(self):
        deadline = time.monotonic() + 45
        while True:
            try:
                return super().check_profile()
            except (URLError, ConnectionError):
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.25)

    def synced(self, account):
        deadline = time.monotonic() + 90
        while True:
            try:
                return super().synced(account)
            except RpcError as error:
                if (
                    error.rpc_message
                    != "Authenticated Orchard replay source unavailable"
                    or time.monotonic() >= deadline
                ):
                    raise
                time.sleep(0.25)

    def stop(self):
        if self.process is not None:
            self.process.send_signal(signal.SIGTERM)
            assert self.process.wait(timeout=60) == 0
            self.process = None


def public_frame(node, txid, fee):
    public = node.rpc("wallet.getrawtransaction", [txid, True])
    assert public["format"] == "dinero_private_migration" and public["fee_una"] == fee
    assert public["vin"] == [] and public["vout"] == []
    assert not (
        {"value_una", "receiving_una", "exit_balance", "credit_balance", "address"}
        & set(public)
    )
    result = node.rpc("wallet.getrawtransaction", [txid, False])
    raw = bytes.fromhex(result if isinstance(result, str) else result["hex"])
    digest = hashlib.sha256(hashlib.sha256(raw).digest()).digest()
    assert txid == digest[::-1].hex()
    assert raw[:15] == HEADER and struct.unpack_from("<I", raw, 15)[0] == len(raw) - 19
    assert struct.unpack_from("<BQ", raw, 19) == (1, fee)
    offset = 28
    for tag in (b"DNMEXIT1", b"DNMCRED1"):
        length = struct.unpack_from("<I", raw, offset)[0]
        offset += 4
        leg(raw[offset : offset + length], tag)
        offset += length
    assert len(raw) - offset == 64
    return raw


def check_observer(sender, ids, quotes):
    observer = ForkNode(sender.binary, sender.migrator)
    try:
        observer.start()
        for height in range(1, 121):
            block_hash = sender.rpc("getblockhash", [height])
            block = sender.rpc("getblock", [block_hash, 0])
            assert observer.rpc("submitblock", [block]) == {}
        assert observer.rpc("getbestblockhash") == sender.rpc("getbestblockhash")
        for txid, quote in zip(ids, quotes):
            assert public_frame(observer, txid, quote["fee_una"]) == public_frame(
                sender, txid, quote["fee_una"]
            )
        print(
            "Independent node verified all 120 blocks from genesis and decoded both transactions without the owners' keys",
            flush=True,
        )
    finally:
        observer.stop()
        shutil.rmtree(observer.root)


def widget_submit(node, binary, amount, fee, recipient=None, change=None):
    def display(una):
        return f"{una//100000000}.{una%100000000:08d}"

    home = node.root / "qt-home"
    home.mkdir(mode=0o700, exist_ok=True)
    args = [
        str(binary.resolve()),
        str(node.datadir),
        str(node.ports[0]),
        display(amount),
        display(fee),
    ]
    if recipient:
        args.extend([recipient, display(change)])
    proc = subprocess.run(
        args,
        env={
            **os.environ,
            "QT_QPA_PLATFORM": "offscreen",
            "HOME": str(home),
            "XDG_CONFIG_HOME": str(home),
            "DINERO_RPC_URL": f"http://127.0.0.1:{node.ports[0]}/",
        },
        text=True,
        capture_output=True,
        timeout=140,
    )
    assert proc.returncode == 0, f"Qt exit {proc.returncode}: {proc.stderr[-3500:]}"
    action = "WITHDREW" if recipient else "MIGRATED"
    return re.search(rf"^{action} ([0-9a-f]{{64}})$", proc.stdout, re.M).group(1)


def check_withdrawal(sender, miner, widget):
    # This independent node owns only its transparent wallet and has never seen the withdrawal.
    recipient = ForkNode(sender.binary, sender.migrator)
    amount = 60000
    owner_balance = lambda: sender.rpc("wallet.orchard.migrationinfo", {"account": 3})[
        "dinero_balance_una"
    ]

    def follow(height):
        block_hash = sender.rpc("getblockhash", [height])
        assert (
            recipient.rpc("submitblock", [sender.rpc("getblock", [block_hash, 0])])
            == {}
        )
        assert recipient.rpc("getbestblockhash") == block_hash

    try:
        recipient.start()
        assert recipient.rpc(
            "wallet.createhd", ["withdrawal-recipient", 12, "", recipient.password]
        )["success"]
        assert recipient.rpc("wallet.unlock", [recipient.password, 1800])["success"]
        address = recipient.rpc("wallet.getnewaddress", ["taproot", "regtest"])[
            "address"
        ]
        for height in range(1, 122):
            follow(height)
        before = owner_balance()
        params = {"account": 3, "address": address, "amount_una": amount}
        offer = sender.rpc("wallet.orchard.withdrawalinfo", params)
        assert (
            offer["active"]
            and offer["receiver"] == address
            and offer["amount_una"] == amount
        )
        fee = offer["fee_una"]
        assert offer["change_una"] == before - amount - fee
        reviewed = {**params, "quote": offer["quote"]}
        qt_id = (
            widget_submit(sender, widget, amount, fee, address, offer["change_una"])
            if widget
            else None
        )
        sent = sender.rpc("wallet.orchard.withdraw", reviewed)
        txid = sent["txid"]
        assert sent["admitted"] and (not widget or qt_id == txid)
        assert sender.rpc("wallet.orchard.withdraw", reviewed)["txid"] == txid
        desc = sender.rpc("wallet.getrawtransaction", [txid, True])
        assert desc["format"] == "dinero_private_withdrawal" and desc["fee_una"] == fee
        assert (
            desc["vin"] == []
            and len(desc["vout"]) == 1
            and desc["vout"][0]["value_una"] == amount
        )
        raw = bytes.fromhex(desc["hex"])
        assert struct.unpack_from("<BQQ", raw, 19) == (3, fee, amount)
        assert fee == len(raw)  # the private regtest fixture relays at 1 una/vbyte

        overclaim = bytearray(raw)
        struct.pack_into("<Q", overclaim, 28, amount + 1)
        try:
            recipient.rpc("mempool.sendrawtransaction", [overclaim.hex()])
        except RpcError as err:
            assert "status 13" in str(err), str(err)  # Rust Status::BalanceMismatch
        else:
            raise AssertionError("one-unit overclaim admitted")
        assert not recipient.rpc("getrawmempool")
        # The exact original is admissible on that same unspent parent.
        assert txid in str(recipient.rpc("mempool.sendrawtransaction", [raw.hex()]))
        print(
            f"PASS one-unit overclaim: {amount + 1} rejected for balance mismatch, original {amount} accepted",
            flush=True,
        )

        block = sender.mine(miner)
        follow(122)
        sender.synced(3)
        assert owner_balance() == before - amount - fee
        coin = recipient.rpc("gettxout", [txid, 0])
        assert (
            coin["value_una"] == amount
            and coin["height"] == 122
            and not coin["coinbase"]
        )
        script = coin["scriptPubKey"]["hex"]
        assert script == desc["vout"][0]["scriptPubKey"]["hex"]

        def spendable_recipient_coin():
            return any(
                c["txid"] == txid
                and c["vout"] == 0
                and c["amount_una"] == amount
                and c["spendable"]
                for c in recipient.rpc("wallet.listunspent", [1])
            )

        recipient.wait(
            spendable_recipient_coin, "withdrawal found by the recipient wallet"
        )
        # Sign the same confirmed outpoint through the raw wallet API. 0.0006 DIN
        # used to truncate to 59,999 una in the signing digest.
        unsigned = recipient.rpc(
            "wallet.createrawtransaction",
            [[{"txid": txid, "vout": 0}], {miner: 0.00059}],
        )
        prevout = {
            "txid": txid,
            "vout": 0,
            "scriptPubKey": script,
            "amount": amount / 100000000,
        }
        manual = recipient.rpc(
            "wallet.signrawtransaction", [unsigned["hex"], [prevout]]
        )
        assert manual["complete"]
        acceptance = sender.rpc("mempool.testmempoolaccept", [manual["hex"]])
        assert acceptance[0]["allowed"], acceptance
        # The recipient's ordinary Send uses its selected, indexed coin in integer base units.
        paid = recipient.rpc(
            "wallet.sendtoaddress", {"address": miner, "amount_una": amount - 10000}
        )
        child_id = paid["txid"] if isinstance(paid, dict) else paid
        child_raw = recipient.rpc("wallet.getrawtransaction", [child_id, False])["hex"]
        spend = recipient.rpc("wallet.decoderawtransaction", [child_raw])
        assert (
            len(spend["vin"]) == 1
            and spend["vin"][0]["txid"] == txid
            and spend["vin"][0]["vout"] == 0
        )
        assert spend["txid"] in str(
            sender.rpc("mempool.sendrawtransaction", [child_raw])
        )
        spend_block = sender.mine(miner)
        follow(123)
        assert spend["txid"] in sender.rpc("getblock", [spend_block, 1])["tx"]
        assert not recipient.rpc("gettxout", [txid, 0])
        print(
            f"PASS recipient independently signed and spent withdrawal {txid}:0 ({amount} una) in block 123",
            flush=True,
        )

        sender.rpc("blockchain.invalidateblock", [spend_block])
        assert sender.rpc("gettxout", [txid, 0])["value_una"] == amount
        sender.rpc("blockchain.invalidateblock", [block])
        sender.synced(3)
        assert sender.rpc("getblockcount") == 121 and owner_balance() == before
        assert not sender.rpc("gettxout", [txid, 0])
        assert not sender.rpc("gettxout", [spend["txid"], 0])
        recipient.rpc("blockchain.invalidateblock", [block])
        assert recipient.rpc("getblockcount") == 121
        assert not recipient.rpc("gettxout", [txid, 0])
        recipient.wait(
            lambda: not spendable_recipient_coin(),
            "recipient wallet removed disconnected payout",
        )
        print(
            f"PASS rollback: restored shielded balance {before} una, removed payout and descendant; fee {fee} una",
            flush=True,
        )
    finally:
        recipient.stop()
        shutil.rmtree(recipient.root)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument(
        "--qt-widget",
        type=Path,
        help="submit the first migration using the real Qt review dialog",
    )
    parser.add_argument(
        "--save-upgrade-fixture",
        type=Path,
        help="save a stopped synthetic height-119 wallet for platform tests",
    )
    args = parser.parse_args()
    node = ForkNode(args.daemon, args.storage_migrator)
    print("Isolated regtest", node.root, flush=True)
    try:
        node.start()
        assert node.rpc("wallet.createhd", [node.wallet, 12, "", node.password])[
            "success"
        ]
        assert node.rpc("wallet.unlock", [node.password, 3600])["success"]
        node.refresh_wallet_binding()
        miner = node.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
        node.generate(101, miner)
        node.mine(miner)
        accounts = (3, 17)
        first, second = [
            node.rpc("wallet.orchard.createaccount", {"account": a})["address"]
            for a in accounts
        ]
        for a in accounts:
            node.synced(a)
        small_account = 21
        small = node.rpc("wallet.orchard.createaccount", {"account": small_account})[
            "address"
        ]
        node.synced(small_account)
        values = (430123, 731789)
        req = node.operation(
            3,
            "a7" + "00" * 31,
            [
                {"address": first, "amount_una": values[0]},
                {"address": second, "amount_una": values[1]},
                *[
                    {"address": small, "amount_una": value}
                    for value in (20000, 1, 2, 3)
                ],
            ],
        )
        req["fee_una"] = 50000
        node.ready("shield", req)
        node.mine(miner)
        for a in accounts:
            node.synced(a)
        info = lambda a: node.rpc("wallet.orchard.migrationinfo", {"account": a})
        assert not info(3)["active"] and not info(17)["active"]
        while node.rpc("getblockcount") < 119:
            node.mine(miner)
            node.synced(3)
        for a in accounts:
            node.synced(a)
        if args.save_upgrade_fixture:
            receiver = node.rpc("wallet.getshieldedaddress", {"account": 0, "j": 0})[
                "address"
            ]
            args.save_upgrade_fixture.with_suffix(".receiver").write_text(
                receiver + "\n"
            )
            node.stop()
            shutil.copytree(node.datadir, args.save_upgrade_fixture)
            node.start()
            node.rpc("wallet.open", [node.wallet])
            assert node.rpc("wallet.unlock", [node.password, 3600])["success"]
            node.refresh_wallet_binding()
            for a in accounts:
                node.synced(a)
        node.synced(small_account)
        small_quote = info(small_account)
        assert small_quote["orchard_balance_una"] == 20006
        assert small_quote["fee_una"] + small_quote["receiving_una"] == 20001
        quotes = [info(a) for a in accounts]
        ids = []
        shapes = []
        for a, value, q in zip(accounts, values, quotes):
            assert (
                q["active"]
                and q["orchard_balance_una"] == value
                and q["dinero_balance_una"] == 0
            )
            assert q["receiving_una"] == value - q["fee_una"]
            params = {"account": a, "quote": q["quote"]}
            qt_txid = None
            if args.qt_widget and a == 3:
                qt_txid = widget_submit(
                    node, args.qt_widget, q["receiving_una"], q["fee_una"]
                )
                print(
                    "Qt reviewed the private amount and fee and submitted account 3",
                    flush=True,
                )
            res = node.rpc("wallet.orchard.migrate", params)
            if qt_txid:
                assert qt_txid == res["txid"]
            assert res["admitted"] and not res["confirmed"]
            txid = res["txid"]
            assert node.rpc("wallet.orchard.migrate", params)["txid"] == txid
            ids.append(txid)
            shapes.append(len(public_frame(node, txid, q["fee_una"])))
        assert shapes[0] == shapes[1] and quotes[0]["fee_una"] == quotes[1]["fee_una"]
        block = node.mine(miner)
        assert node.rpc("getblockcount") == 120
        for a, value, q, txid in zip(accounts, values, quotes, ids):
            node.synced(a)
            observed = info(a)
            assert (
                observed["orchard_balance_una"] == 0
                and observed["dinero_balance_una"] == value - q["fee_una"]
            )
            public_frame(node, txid, q["fee_una"])
        print(
            "Confirmed both private migrations at height 120",
            shapes,
            "bytes; public fee",
            quotes[0]["fee_una"],
            flush=True,
        )
        check_observer(node, ids, quotes)
        node.restart(accounts=accounts)
        for a, q in zip(accounts, quotes):
            assert info(a)["dinero_balance_una"] == q["receiving_una"]
        node.rpc("blockchain.invalidateblock", [block])
        for a, v in zip(accounts, values):
            node.synced(a)
            reverted = info(a)
            assert (
                reverted["orchard_balance_una"] == v
                and reverted["dinero_balance_una"] == 0
            )
        for a, q, txid in zip(accounts, quotes, ids):
            assert (
                node.rpc("wallet.orchard.migrate", {"account": a, "quote": q["quote"]})[
                    "txid"
                ]
                == txid
            )
        node.mine(miner)
        for a, q in zip(accounts, quotes):
            node.synced(a)
            assert info(a)["dinero_balance_una"] == q["receiving_una"]
        activation = node.rpc("orchard.getactivationstatus")
        assert (
            activation["dinero_withdrawal_height"] == 122
            and not activation["dinero_withdrawal_active"]
        )
        early = node.rpc(
            "wallet.orchard.withdrawalinfo",
            {"account": 3, "address": miner, "amount_una": 60000},
        )
        assert not early["active"] and "quote" not in early
        # Spend a newly migrated note through the normal wallet and block validator.
        receiver = info(17)["address"]
        payment = {"account": 3, "address": receiver, "amount_una": 100000}
        price = node.rpc("wallet.orchard.dineropaymentinfo", payment)
        assert (
            price["receiver"] == receiver
            and price["amount_una"] == payment["amount_una"]
        )
        signed = {**payment, "quote": price["quote"]}
        sent = node.rpc("wallet.orchard.senddinero", signed)
        assert sent["admitted"]
        assert node.rpc("wallet.orchard.senddinero", signed)["txid"] == sent["txid"]
        desc = node.rpc("wallet.getrawtransaction", [sent["txid"], True])
        assert (
            desc["format"] == "dinero_private_payment"
            and desc["fee_una"] == price["fee_una"]
        )
        assert desc["vin"] == [] and desc["vout"] == []
        node.mine(miner)
        for a in accounts:
            node.synced(a)
        assert (
            info(3)["dinero_balance_una"]
            == quotes[0]["receiving_una"] - price["fee_una"] - payment["amount_una"]
        )
        assert (
            info(17)["dinero_balance_una"]
            == quotes[1]["receiving_una"] + payment["amount_una"]
        )
        assert node.rpc("wallet.orchard.senddinero", signed)["confirmed"]
        print(
            "Spent migrated funds at height 121 and recovered the recipient payment and sender change",
            flush=True,
        )
        print("Restart, rollback and resubmission passed", flush=True)
        check_withdrawal(node, miner, args.qt_widget)
        node.stop()
    except BaseException:
        if node.process and node.process.poll() is None:
            node.stop()
        raise
    else:
        shutil.rmtree(node.root)


if __name__ == "__main__":
    main()
