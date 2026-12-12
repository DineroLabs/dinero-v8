#!/usr/bin/env python3
"""Run an actual mobile wallet against an independent, private regtest P2P bridge."""
import argparse
import json
from contextlib import ExitStack
import struct
import uuid
from pathlib import Path
import signal
import subprocess
import tempfile
import time

from test_orchard_multinode_cycle import Miner
from test_dinero_private_migration import public_frame


class Bridge(Miner):
    def start(self, extra=()):
        super().start(["--dinero-light-regtest", "--regtest-enforce-pow", "--consensus-sixty-second-height=1",
                       "--p2p.portmap=off", "--connect=0", "--bind=127.0.0.1", *extra])

    def restart(self, reindex=False, accounts=(3,)):
        super().restart(reindex, accounts)

    def stop(self):
        if self.process and self.process.poll() is None:
            self.process.send_signal(signal.SIGTERM)
            self.process.wait(timeout=45)
            self.process = None

    def prepare(self):
        self.start()
        self.rpc("wallet.createhd", [self.wallet, 12, "", self.password])
        self.rpc("wallet.unlock", [self.password, 3600])
        self.refresh_wallet_binding()
        self.address = self.rpc("wallet.getnewaddress", ["taproot", "light-test"])["address"]
        self.generate(101, self.address)
        self.mine(self.address)
        self.snapshot = self.root / "compact.snapshot"
        exported = self.rpc("blockchain.dumptxoutset", [str(self.snapshot), "compact"])
        assert exported["base_height"] == 102 and exported["coins_written"] == 0, exported
        self.rpc("wallet.orchard.createaccount", {"account": 3})
        for _ in range(8):
            self.mine(self.address)
        self.synced(3)
        print("Bridge ready", self.root, self.ports[1], flush=True)


class Phone:
    def __init__(self):
        self.sequence = 0

    def call(self, op, **params):
        seq = self.sequence
        self.sequence += 1
        self.write(f"request-{seq}.json", json.dumps(dict(op=op, **params)).encode())
        end = time.monotonic() + 150
        while time.monotonic() < end:
            if self.process.poll() is not None:
                raise RuntimeError(f"Mobile test process exited during {op}; see {self.log.name}")
            data = self.read(f"reply-{seq}.json")
            if data is not None:
                return json.loads(data)
            time.sleep(.15)
        raise TimeoutError(f"{op} timed out; see {self.log.name}")

    def require(self, op, **params):
        value = self.call(op, **params)
        assert "error" not in value, (op, value)
        return value

    def until(self, op, satisfies, **params):
        end = time.monotonic() + 120
        value = None
        while time.monotonic() < end:
            value = self.call(op, **params)
            if satisfies(value):
                return value
            time.sleep(.4)
        raise AssertionError((op, value))

    def at_tip(self, height, block):
        def same(status):
            return (status.get("network"), status.get("profile"), status.get("stateless"),
                    status.get("storage_mode"), status.get("tip_height"), status.get("tip_hash")) == (
                    "regtest", "ios_utreexo", True, "compact", height, block)
        return self.until("status", same)

    def stop(self):
        if self.process is not None and self.process.poll() is None:
            self.require("stop")
            assert self.process.wait(timeout=40) == 0
        self.process = None

    def close(self):
        try:
            self.stop()
        finally:
            self.log.close()


class IOS(Phone):
    def __init__(self, root, bridge, args):
        super().__init__()
        self.folder = root / "ios"
        self.folder.mkdir()
        self.log = (root / "ios.log").open("wb")
        self.bridge, self.args = bridge, args
        self.spawn()

    def spawn(self):
        sim = ["xcrun", "simctl"]
        if self.args.sim_set:
            sim += ["--set", str(self.args.sim_set.resolve())]
        self.process = subprocess.Popen(sim + ["spawn", self.args.simulator, str(self.args.ios_driver.resolve()),
            str(self.folder), str(self.bridge.snapshot), str(self.bridge.ports[1])], stdout=self.log, stderr=self.log)

    def restart(self):
        self.stop()
        self.spawn()

    def write(self, name, data):
        tmp = self.folder / "request.tmp"
        tmp.write_bytes(data)
        tmp.replace(self.folder / name)

    def read(self, name):
        file = self.folder / name
        return file.read_bytes() if file.exists() else None


class Android(Phone):
    package = "org.dinerolabs.dinerodpi.debug"

    def __init__(self, root, bridge, args):
        super().__init__()
        self.adb = [str(args.adb), "-P", str(args.adb_port), "-s", args.android_serial]
        name = "light-wallet-test-" + uuid.uuid4().hex
        self.folder = "no_backup/" + name
        self.port = "tcp:" + str(bridge.ports[1])
        self.run("reverse", self.port, self.port)
        self.run("shell", "run-as", self.package, "mkdir", "-p", self.folder)
        self.write("compact.snapshot", bridge.snapshot.read_bytes())
        self.log = (root / "android.log").open("wb")
        self.bridge, self.name = bridge, name
        self.spawn()

    def spawn(self):
        self.process = subprocess.Popen(self.adb + ["shell", "am", "instrument", "-w", "-e", "class",
            "org.dinerolabs.dinerodpi.node.LightWalletRegtest", "-e", "bridgePort", str(self.bridge.ports[1]),
            "-e", "controlName", self.name, self.package + ".test/androidx.test.runner.AndroidJUnitRunner"],
            stdout=self.log, stderr=self.log)

    def restart(self):
        self.stop()
        self.spawn()

    def run(self, *args, **kw):
        return subprocess.run(self.adb + list(args), check=True, capture_output=True, timeout=30, **kw)

    def write(self, name, data):
        dst = self.folder + "/" + name
        self.run("shell", "-T", "run-as", self.package, "sh", "-c",
                 f"'cat > {dst}.tmp && mv {dst}.tmp {dst}'", input=data)

    def read(self, name):
        response = self.run("exec-out", "run-as", self.package, "cat", self.folder + "/" + name)
        if response.stdout.startswith(b"cat:") and b"No such file" in response.stdout:
            return None
        return response.stdout

    def close(self):
        try:
            super().close()
        finally:
            self.run("reverse", "--remove", self.port)


def confirm(bridge, phones, ids, height):
    bridge.wait(lambda: set(ids) <= set(bridge.rpc("getrawmempool")), "P2P relay to independent bridge")
    public = [bridge.rpc("wallet.getrawtransaction", [txid, True]) for txid in ids]
    block = bridge.mine(bridge.address)
    assert bridge.rpc("getblockcount") == height
    assert set(ids) <= set(bridge.rpc("getblock", [block, 1])["tx"])
    for phone in phones:
        phone.at_tip(height, block)
    return public


def run_cycle(bridge, phones):
    old = [430123, 731789]
    pay = [90000, 140000]
    payout = [60000, 75000]
    addresses = []
    for phone in phones:
        status = phone.at_tip(110, bridge.rpc("getbestblockhash"))
        assert status["node_supported"] and not status["node_notice"], status
        phone.require("restore")
        phone.until("recover", lambda v: v.get("complete"))
        addresses.append(phone.require("receive")["address"])
    assert addresses[0] != addresses[1]
    request = bridge.operation(3, "58" + "00"*31, [
        dict(address=address, amount_una=value) for address, value in zip(addresses, old)])
    request["fee_una"] = 50000
    bridge.ready("shield", request)
    while bridge.rpc("getblockcount") < 119:
        bridge.mine(bridge.address)
    ids, native, migrated, fees = [], [], [], []
    for phone, total in zip(phones, old):
        phone.at_tip(119, bridge.rpc("getbestblockhash"))
        quote = phone.until("review", lambda v: "amount" in v)
        assert quote["amount"] + quote["fee"] == total and quote["balance"] == 0
        migrated.append(quote["amount"])
        fees.append(quote["fee"])
        native.append(quote["address"])
        ids.append(phone.require("submit")["txid"])
    assert native[0] != native[1] and all(a.startswith("rdinsh1") for a in native)
    confirm(bridge, phones, ids, 120)
    sizes = [len(public_frame(bridge, tx, fee)) for tx, fee in zip(ids, fees)]
    assert sizes == [18252, 18252] and fees[0] == fees[1]
    for phone, amount in zip(phones, migrated):
        phone.until("review", lambda v: v.get("balance") == amount)
    print("PASS private migration", dict(old=old, fees=fees, bytes=sizes, txids=ids), flush=True)

    ids, changes = [], []
    for i, phone in enumerate(phones):
        quote = phone.require("payment", address=native[1-i], amount=pay[i])
        assert quote["amount"] == pay[i] and quote["change"] + pay[i] + quote["fee"] == migrated[i]
        changes.append(quote["change"])
        ids.append(phone.require("submit")["txid"])
    pub = confirm(bridge, phones, ids, 121)
    balances = [changes[i] + pay[1-i] for i in range(2)]
    for i, tx in enumerate(pub):
        assert tx["format"] == "dinero_private_payment" and tx["vin"] == [] and tx["vout"] == []
        assert bytes.fromhex(tx["hex"])[19] == 2
        phones[i].until("review", lambda v: v.get("balance") == balances[i])
    print("PASS shielded payment", dict(amounts=pay, balances=balances, txids=ids), flush=True)

    ids, expected, fees, destinations = [], [], [], []
    for i, phone in enumerate(phones):
        destination = bridge.rpc("wallet.getnewaddress", ["taproot", "light-test"])["address"]
        destinations.append(destination)
        quote = phone.require("withdrawal", address=destination, amount=payout[i])
        assert quote["amount"] == payout[i]
        expected.append(balances[i] - payout[i] - quote["fee"])
        fees.append(quote["fee"])
        ids.append(phone.require("submit")["txid"])
    pub = confirm(bridge, phones, ids, 122)
    for i, tx in enumerate(pub):
        assert tx["format"] == "dinero_private_withdrawal" and tx["vin"] == [] and len(tx["vout"]) == 1
        assert struct.unpack_from("<BQQ", bytes.fromhex(tx["hex"]), 19) == (3, fees[i], payout[i])
        coin = bridge.rpc("gettxout", [ids[i], 0])
        assert coin["value_una"] == tx["vout"][0]["value_una"] == payout[i]
        assert coin["scriptPubKey"]["hex"] == tx["vout"][0]["scriptPubKey"]["hex"]
        def recipient_has_coin():
            return any(u["txid"] == ids[i] and u["vout"] == 0 and u["amount_una"] == payout[i]
                       and u["address"] == destinations[i] and u["spendable"]
                       for u in bridge.rpc("wallet.listunspent", [1]))
        bridge.wait(recipient_has_coin, "spendable coin at the reviewed transparent destination")
        phones[i].until("review", lambda v: v.get("balance") == expected[i])
    print("PASS transparent withdrawal", dict(payouts=payout, fees=fees, balances=expected, txids=ids), flush=True)

    tip = bridge.rpc("getbestblockhash")
    bridge.restart(accounts=(3,))
    assert bridge.rpc("getbestblockhash") == tip
    for phone, balance in zip(phones, expected):
        phone.restart()
        phone.at_tip(122, tip)
        assert phone.require("resume")["resumed"]
        phone.until("review", lambda value: value.get("balance") == balance)
    print("PASS bridge and both light wallets recovered after restart", flush=True)


def main():
    if not __debug__:
        raise SystemExit("run without Python optimized mode; assertions are required")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("daemon")
    parser.add_argument("migrator")
    parser.add_argument("--ios-driver", type=Path, required=True)
    parser.add_argument("--simulator", required=True)
    parser.add_argument("--sim-set", type=Path)
    parser.add_argument("--adb", default="adb")
    parser.add_argument("--adb-port", type=int, default=5037)
    parser.add_argument("--android-serial", required=True)
    args = parser.parse_args()
    bridge = Bridge(args.daemon, args.migrator)
    with ExitStack() as stack:
        stack.callback(bridge.stop)
        bridge.prepare()
        root = Path(tempfile.mkdtemp(prefix="dinero-light-wallets-")).resolve()
        print("Mobile evidence", root, flush=True)
        phones = []
        for kind in (IOS, Android):
            phone = kind(root, bridge, args)
            stack.callback(phone.close)
            phones.append(phone)
        run_cycle(bridge, phones)


if __name__ == "__main__":
    main()
