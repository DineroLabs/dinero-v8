"""Run the NodeCore ABI inside an iOS simulator or Android emulator across cold binary replacements."""
import argparse
import json
import os
from pathlib import Path
import queue
import shutil
import subprocess
import tempfile
import threading
import time
import uuid

from exercise import MNEMONIC
from stack import HERE, digest
from wallet_cycle import Follower, WalletMiner, acceptance, confirmed_bytes, follow

def until(function, label, timeout=240):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        value = function()
        if value:
            return value
        time.sleep(0.5)
    raise RuntimeError("timeout: " + label)

class Device:
    def __init__(self, platform, serial, work, port):
        self.platform = platform
        self.serial = serial
        self.work = work
        self.port = port
        self.process = None
        if platform == "android":
            self.adb = ["adb", "-s", serial]
            self.remote = "/data/local/tmp/dinero-qualification-" + uuid.uuid4().hex
            subprocess.run([*self.adb, "shell", "mkdir", "-p", self.remote + "/wallet"], check=True)
            subprocess.run([*self.adb, "reverse", f"tcp:{port}", f"tcp:{port}"], check=True)
            self.datadir = self.remote + "/wallet"
        else:
            self.datadir = str(work / "wallet")
            Path(self.datadir).mkdir()
        self.logs = (work / "device.log").open("ab")

    def start(self, artifact, phase, snapshot=None):
        executable = artifact / "regtest/shielded_wallet_driver"
        if self.platform == "android":
            target = self.remote + "/" + phase
            subprocess.run([*self.adb, "push", str(executable.parent), target], check=True, stdout=subprocess.DEVNULL)
            subprocess.run([*self.adb, "shell", "chmod", "755", target + "/shielded_wallet_driver"], check=True)
            cmd = [*self.adb, "shell", "-T", "env", "LD_LIBRARY_PATH=" + target, target + "/shielded_wallet_driver"]
        else:
            cmd = ["xcrun", "simctl", "spawn", self.serial, str(executable)]
        self.process = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.logs, text=True)
        self.answers = queue.Queue()
        # Bind the reader to this process; no old reader can consume a new reply.
        def read(stream, answers):
            for line in stream:
                if line.startswith("DINERO_REPLY "):
                    answers.put(json.loads(line.removeprefix("DINERO_REPLY ")))
            answers.put(None)
        threading.Thread(target=read, args=(self.process.stdout, self.answers), daemon=True).start()
        config = dict(network="regtest", sync_profile="ios_utreexo", max_peers=1,
                      addnode="127.0.0.1:" + str(self.port), verbose_logging=True)
        if snapshot:
            if self.platform == "android":
                source = self.remote + "/activation-parent.dat"
                subprocess.run([*self.adb, "push", str(snapshot), source], check=True)
            else:
                source = str(snapshot)
            config["assumeutxo_snapshot"] = source
        if self.call("start", datadir=self.datadir, config=config) != 0:
            raise RuntimeError("regtest NodeCore startup failed")

    def call(self, op, **fields):
        self.process.stdin.write(json.dumps(dict(op=op, **fields)) + "\n")
        self.process.stdin.flush()
        value = self.answers.get(timeout=240)
        if value is None or isinstance(value, dict) and "driver_error" in value:
            raise RuntimeError(f"mobile {op} failed: {value}")
        return value

    def rpc(self, method, params):
        value = self.call("rpc", method=method, params=params)
        if isinstance(value, dict) and "error" in value:
            raise RuntimeError(f"{method}: {value['error']}")
        return value

    def open_wallet(self, name, password):
        assert self.rpc("wallet.open", [name])["success"]
        assert self.rpc("wallet.unlock", [password, 3600])["success"]
        return self.binding(name)

    def binding(self, name):
        return {"wallet_binding": self.rpc("wallet.orchard.getwalletbinding",
                                           {"wallet_name": name})["wallet_binding"]}

    def stop(self):
        if self.process:
            p = self.process
            try:
                assert self.call("stop") == 0
                p.stdin.close()
                assert p.wait(timeout=60) == 0
            finally:
                if p.poll() is None:
                    p.kill()
                    p.wait()
                self.process = None

    def close(self):
        try:
            self.stop()
        finally:
            self.logs.close()
            if self.platform == "android":
                subprocess.run([*self.adb, "reverse", "--remove", f"tcp:{self.port}"], check=True)
                subprocess.run([*self.adb, "shell", "rm", "-rf", self.remote], check=True)

def run(args):
    os.environ["DINERO_TEST_AUTOMATIC_STORAGE_UPGRADE"] = "1"
    destination = args.output.resolve()
    destination.mkdir(parents=True, exist_ok=False)
    work = Path(tempfile.mkdtemp(prefix="dinero-sdk-cycle-")).resolve()
    prior, new, rollback = (p.resolve() for p in (args.prior, args.candidate, args.rollback))
    miner = WalletMiner(args.old_node, args.old_node)
    miner.coupled_release, miner.accounts = True, (3, 17)
    peer = device = None
    records = []
    fixed_key, fixed_receive, fixed_change = (HERE / "zip32-regtest.txt").read_text().splitlines()
    try:
        miner.start()
        peer = Follower(args.new_node, "candidate", miner.ports[1])
        peer.start()
        device = Device(args.platform, args.serial, work, miner.ports[1])
        assert miner.rpc("wallet.createhd", [miner.wallet, 12, "", miner.password])["success"]
        assert miner.rpc("wallet.unlock", [miner.password, 3600])["success"]
        miner.refresh_wallet_binding()
        destination_t = miner.rpc("wallet.getnewaddress", ["taproot", "mobile funding"])["address"]
        assert len(miner.generate(101, destination_t)) == 101
        # Use the mobile snapshot-import and preactivation enrollment paths.
        # A plain stateless sync has no Orchard activation baseline.
        snapshot = work / "activation-parent.dat"
        miner.rpc("blockchain.dumptxoutset", [str(snapshot)])
        assert snapshot.is_file()
        device.start(prior, "prior", snapshot)

        def sync():
            tip = miner.rpc("getbestblockhash")
            until(lambda: device.rpc("getbestblockhash", []) == tip, "mobile validated parent", 360)
            follow(miner, peer, "same parent with mobile")

        def identity(binding, expected_amount):
            def settled():
                bal = device.rpc("wallet.orchard.getbalance", dict(binding, account=0))
                return bal.get("confirmed_una") == expected_amount and bal.get("account_caught_up_to_captured_source")
            until(settled, "mobile account balance and checkpoint")
            row, = device.rpc("wallet.orchard.listaccounts", binding)["accounts"]
            fvk = device.rpc("wallet.orchard.exportviewingkey", dict(binding, account=0,
                              reveals_all_payments=True))["viewing_key"]
            receive, change = device.call("addresses", viewing_key=fvk)
            assert row["first_receive_address"] == receive
            return fvk, receive, change

        def confirm(txid):
            record = acceptance(miner, [peer], txid, destination)
            block = miner.mine(destination_t)
            sync()
            confirmed_bytes(miner, [peer], record, block)
            records.append(dict(**record, block=block))

        def fund(rid, receivers):
            request = miner.operation(3, f"{rid:064x}", receivers)
            confirm(miner.ready("shield", request))

        def pay(binding, rid, amount):
            balance = device.rpc("wallet.orchard.getbalance", dict(binding, account=0))
            q = dict(binding, account=0, request_id=f"{rid:064x}", expected_revision=balance["account_revision"],
                     payments=[{"address": payout, "amount_una": amount}], outputs=[], fee_una=10000)
            assert device.rpc("wallet.orchard.queuespend", q)["proof_queued"]
            def signed():
                result = device.call("rpc", method="wallet.orchard.finishspend",
                                     params=dict(binding, account=0, request_id=q["request_id"]))
                if "error" not in result:
                    return result["txid"]
                if result.get("proof_state") in ("queued", "proving", "pending") or "reservation retained" in str(result.get("error")):
                    return None
                raise RuntimeError(f"mobile spend failed: {result}")
            txid = until(signed, "mobile proof and signature")
            # Obtain bytes from the wallet itself. Relay must preserve the whole
            # witness on both independent full validators at the common parent.
            raw = bytes.fromhex(device.rpc("wallet.getrawtransaction", [txid])["hex"])
            until(lambda: txid in miner.rpc("getrawmempool"), "mobile transaction relay to prior full node")
            assert raw == bytes.fromhex(miner.rpc("wallet.getrawtransaction", [txid])["hex"])
            confirm(txid)

        sync()
        name, password = "upgrade-owner", "regtest-qualification-only"
        assert device.rpc("wallet.createhd", [name, 12, "", password])["success"]
        owner = device.open_wallet(name, password)
        enrolled = device.rpc("wallet.orchard.enrollpreactivation", owner)
        assert enrolled["enrolled"] and enrolled["checkpoint_height"] == 101
        first = device.rpc("wallet.orchard.createaccount", dict(owner, account=0))["address"]
        miner.mine(destination_t)
        sync()
        for a in miner.accounts:
            miner.rpc("wallet.orchard.createaccount", {"account": a})
        payout = miner.rpc("wallet.orchard.getnewaddress", {"account": 3})["address"]
        fund(11, [{"address": first, "amount_una": 200000}, {"address": fixed_receive, "amount_una": 70000}])
        old_identity = identity(owner, 200000)
        device.stop()
        device.start(new, "candidate")
        sync()
        owner = device.open_wallet(name, password)
        assert identity(owner, 200000) == old_identity
        pay(owner, 12, 190000)
        identity(owner, 0)
        fund(13, [{"address": first, "amount_una": 120000}])
        identity(owner, 120000)
        device.stop()
        device.start(rollback, "rollback")
        sync()
        owner = device.open_wallet(name, password)
        assert identity(owner, 120000) == old_identity
        pay(owner, 14, 110000)
        device.stop()
        device.start(new, "recovery")
        sync()
        restored = "restored-seed"
        assert device.rpc("wallet.restore", {"name": restored, "mnemonic": MNEMONIC, "rescan": False})["success"]
        assert device.rpc("wallet.encrypt", [password])["success"]
        binding = device.open_wallet(restored, password)
        until(lambda: device.rpc("wallet.orchard.recoveraccount0", binding).get("complete"),
              "recover historical account zero", 360)
        assert identity(binding, 70000) == (fixed_key, fixed_receive, fixed_change)
        pay(binding, 15, 60000)
        reports = [json.loads((p / "build.json").read_text()) for p in (prior, new, rollback)]
        (destination / "mobile-wallet.json").write_text(json.dumps(dict(platform=args.platform,
            target=args.serial, builds=reports, same_datadir=True, transactions=records), indent=2) + "\n")
    finally:
        try:
            if device:
                device.close()
        finally:
            for node in (peer, miner):
                if node:
                    if node.process and node.process.poll() is None:
                        node.stop()
                    shutil.rmtree(node.root, ignore_errors=True)
            shutil.rmtree(work, ignore_errors=True)

if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--platform", choices=("ios", "android"), required=True)
    ap.add_argument("--serial", required=True)
    for name in ("old-node", "new-node", "prior", "candidate", "rollback", "output"):
        ap.add_argument("--" + name, type=Path, required=True)
    run(ap.parse_args())
