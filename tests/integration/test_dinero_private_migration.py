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
                qt_home = node.root / "qt-home"
                qt_home.mkdir(mode=0o700)
                env = {
                    **os.environ,
                    "QT_QPA_PLATFORM": "offscreen",
                    "HOME": str(qt_home),
                    "XDG_CONFIG_HOME": str(qt_home),
                    "DINERO_RPC_URL": f"http://127.0.0.1:{node.ports[0]}/",
                }

                def display(una):
                    return f"{una//100000000}.{una%100000000:08d}"

                proc = subprocess.run(
                    [
                        str(args.qt_widget.resolve()),
                        str(node.datadir),
                        str(node.ports[0]),
                        display(q["receiving_una"]),
                        display(q["fee_una"]),
                    ],
                    env=env,
                    text=True,
                    capture_output=True,
                    timeout=140,
                )
                if proc.returncode:
                    raise AssertionError(
                        f"Qt exit {proc.returncode}: {proc.stderr[-3500:]}"
                    )
                qt_txid = re.search(
                    r"^MIGRATED ([0-9a-f]{64})$", proc.stdout, re.M
                ).group(1)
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
        node.stop()
    except BaseException:
        if node.process and node.process.poll() is None:
            node.stop()
        raise
    else:
        shutil.rmtree(node.root)


if __name__ == "__main__":
    main()
