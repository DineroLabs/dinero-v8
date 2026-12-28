"""Run the NodeCore ABI inside an iOS simulator or Android emulator across cold binary replacements."""
import argparse
import json
import os
from pathlib import Path
import queue
import re
import shutil
import subprocess
import tempfile
import threading
import time

from exercise import MNEMONIC
from android_fixture import AndroidFixture
from stack import HERE, digest
from wallet_cleanup import clean_wallets, finish
from wallet_cycle import CATCHING_UP, Follower, WalletMiner, acceptance, confirmed_bytes, follow

class RpcPaused(RuntimeError):
    """NodeCore temporarily closed RPC admission while reopening its chain."""

def until(function, label, timeout=240):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        value = function()
        if value:
            return value
        time.sleep(0.5)
    raise RuntimeError("timeout: " + label)

def recovered_seed(device, name, binding, expected_tip):
    # wallet.restore starts its own authenticated recovery worker on unlock.
    # A competing pass may refuse while that same wallet is still recovering.
    # Read its state first: the worker can finish before the refusal arrives.
    try:
        info = device.rpc("wallet.getwalletinfo", [])
    except RuntimeError as refusal:
        if CATCHING_UP not in str(refusal):
            raise
        return False
    recovering = (info.get("walletname") == name and
                  info.get("orchard_account0_recovery", {}).get("state") == "in_progress")
    progress = device.call("rpc", method="wallet.orchard.recoveraccount0", params=binding)
    if "error" in progress:
        if recovering and progress.get("error_code") == "account0_recovery_unavailable":
            return False
        raise RuntimeError("fixed-seed account recovery failed: " + str(progress["error"]))
    if not progress["complete"]:
        return False
    if progress["generated"] is not False or progress["checkpoint_hash"] != expected_tip:
        raise ValueError("fixed-seed account recovery returned a different origin or chain tip")
    return progress

class Device:
    def __init__(self, platform, serial, work, port):
        self.platform = platform
        self.serial = serial
        self.work = work
        self.port = port
        self.process = None
        self.phase = "setup"
        if platform == "android":
            self.android = AndroidFixture(serial, work)
            subprocess.run([*self.android.adb, "reverse", f"tcp:{port}", f"tcp:{port}"], check=True)
        else:
            subprocess.run(["xcrun", "simctl", "bootstatus", serial, "-b"], check=True, timeout=600)
            self.datadir = str(work / "wallet")
            Path(self.datadir).mkdir()
        self.logs = (work / "device.log").open("ab")

    def start(self, artifact, phase, chain=None):
        self.phase = phase
        executable = artifact / "regtest/shielded_wallet_driver"
        if self.platform == "android":
            datadir, cmd = self.android.install(artifact, chain)
            if hasattr(self, "datadir") and self.datadir != datadir:
                raise ValueError("Android replacement selected a different wallet directory")
            self.datadir = datadir
        else:
            cmd = ["xcrun", "simctl", "spawn", self.serial, str(executable)]
        self.process = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.logs, text=True)
        self.transport_open = True
        self.answers = queue.Queue()
        # Bind the reader to this process; no old reader can consume a new reply.
        def read(stream, answers):
            try:
                for line in stream:
                    if line.startswith("DINERO_REPLY "):
                        answers.put(json.loads(line.removeprefix("DINERO_REPLY ")))
            except (OSError, ValueError):
                pass
            finally:
                answers.put(None)
        threading.Thread(target=read, args=(self.process.stdout, self.answers), daemon=True).start()
        config = dict(network="regtest", sync_profile="ios_utreexo", max_peers=1,
                      addnode="127.0.0.1:" + str(self.port), verbose_logging=True)
        if chain and self.platform == "ios":
            for part in chain.iterdir():
                if part.is_dir():
                    shutil.copytree(part, Path(self.datadir) / part.name)
                else:
                    shutil.copy2(part, Path(self.datadir) / part.name)
        if self.call("start", datadir=self.datadir, config=config) != 0:
            raise RuntimeError("regtest NodeCore startup failed")

    def call(self, op, **fields):
        if not self.transport_open:
            raise ConnectionError("mobile driver connection is closed")
        try:
            self.process.stdin.write(json.dumps(dict(op=op, **fields)) + "\n")
            self.process.stdin.flush()
            value = self.answers.get(timeout=240)
        except queue.Empty as error:
            self.transport_open = False
            raise TimeoutError(f"mobile {op} timed out") from error
        except (OSError, ValueError) as error:
            self.transport_open = False
            raise ConnectionError(f"mobile {op} request failed") from error
        if value is None:
            self.transport_open = False
            if self.platform == "android":
                self.require_worker()
            raise ConnectionError(f"mobile driver closed during {op}")
        if value == {"driver_error": "RPC returned no response"}:
            raise RpcPaused("NodeCore did not admit the RPC")
        if isinstance(value, dict) and "driver_error" in value:
            raise RuntimeError(f"mobile {op} failed: {value}")
        return value

    def require_worker(self):
        for line in reversed(self.android.diagnostics()):
            if "[nodecore_ffi] worker stopped: " in line:
                raise RuntimeError(line.strip())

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
                if p.poll() is None:
                    native_status = self.call("stop")
                    if native_status != 0:
                        raise RuntimeError(f"mobile NodeCore stop returned {native_status}")
                    p.stdin.close()
                status = p.wait(timeout=60)
                if status:
                    raise RuntimeError(f"mobile driver transport exited with status {status}")
            finally:
                if p.poll() is None:
                    p.kill()
                    p.wait()
                self.process = None

                if self.platform == "android":
                    self.android.stop()

    def close(self):
        actions = [self.stop, self.logs.close]
        if self.platform == "android":
            actions.extend((lambda: subprocess.run([*self.android.adb, "reverse", "--remove", f"tcp:{self.port}"],
                                                   capture_output=True, timeout=15), self.android.close))
        finish(actions)

def run(args):
    if not __debug__:
        raise RuntimeError("wallet qualification requires Python assertions")
    os.environ["DINERO_TEST_AUTOMATIC_STORAGE_UPGRADE"] = "1"
    destination = args.output.resolve()
    destination.mkdir(parents=True, exist_ok=False)
    prior, new, rollback = (p.resolve() for p in (args.prior, args.candidate, args.rollback))
    reports = []
    for product in (prior, new, rollback):
        report = json.loads((product / "build.json").read_text())
        drivers = {p.name: digest(p) for p in (product / "regtest").iterdir()}
        driver = "libshielded_wallet_driver.so" if args.platform == "android" else "shielded_wallet_driver"
        if driver not in drivers or drivers != report["regtest_binaries"]:
            raise ValueError("regtest binaries differ from build receipt: " + str(product))
        reports.append(report)
    if reports[0] != reports[2]:
        raise ValueError("rollback SDK must match the funding SDK")
    miner = peer = bootstrap = device = None
    records = []
    checks = {}
    activation = funding = None
    fixed_key, fixed_receive, fixed_change, change_receiver = (HERE / "zip32-regtest.txt").read_text().splitlines()
    work = Path(tempfile.mkdtemp(prefix="dinero-sdk-cycle-")).resolve()
    try:
        miner = WalletMiner(args.old_node, args.old_node)
        miner.coupled_release, miner.accounts = True, (3, 17)
        print(f"Starting prior full node for {args.platform}/{reports[1]['variant']}", flush=True)
        miner.start(readiness_timeout=300)
        peer = Follower(args.new_node, "candidate", miner.ports[1])
        peer.start()
        bootstrap = Follower(args.old_node, "prior-source", miner.ports[1])
        bootstrap.start()
        assert miner.rpc("wallet.createhd", [miner.wallet, 12, "", miner.password])["success"]
        assert miner.rpc("wallet.unlock", [miner.password, 3600])["success"]
        miner.refresh_wallet_binding()
        destination_t = miner.rpc("wallet.getnewaddress", ["taproot", "mobile funding"])["address"]
        assert len(miner.generate(101, destination_t)) == 101
        # Like the full-backing SDK fixture, begin at an independently
        # replayed parent. Use a stopped walletless validator, allowlist the
        # selected chain stores, and create the funded wallet on the target.
        follow(miner, peer, "validated activation parent")
        follow(miner, bootstrap, "prior SDK bootstrap parent")
        bootstrap.stop()
        chain = work / "chain"
        chain.mkdir()
        for name in ("blockchain", "blocks", "headers"):
            shutil.copytree(bootstrap.datadir / name, chain / name)
        shutil.copy2(bootstrap.datadir / "regtest-pow-profile", chain)
        (chain / "dinero.conf").write_text(
            "listen=0\ndnsseed=0\nfixedseeds=0\ndiscover=0\nwallet.socket.enable=0\n"
            f"connect=127.0.0.1:{miner.ports[1]}\n")
        # Boot a fresh simulator after the host validators have initialized
        # and independently reached the funding parent on the hosted runner.
        device = Device(args.platform, args.serial, work, miner.ports[1])
        device.start(prior, "prior", chain)

        def sync():
            tip = miner.rpc("getbestblockhash")
            diagnostic_at = time.monotonic() + 5
            def at_parent():
                nonlocal diagnostic_at
                if args.platform == "android" and time.monotonic() >= diagnostic_at:
                    device.require_worker()
                    diagnostic_at = time.monotonic() + 5
                try:
                    return device.rpc("getbestblockhash", []) == tip
                except RpcPaused:
                    return False
            until(at_parent, "mobile validated parent", 360)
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
            # Keep the mobile SDK's one full peer available while funding.
            # The Core cycle separately tests restart of the shield signer.
            confirm(miner.ready("shield", request, check_restart=False))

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
        # The production preactivation enrollment RPC accepts a recovered
        # wallet with an intact empty catalog. Use a distinct public test
        # phrase here; the separate account-zero recovery later uses MNEMONIC.
        fixture_phrase = "legal winner thank year wave sausage worth useful legal winner thank yellow"
        assert device.rpc("wallet.restore", {"name": name, "mnemonic": fixture_phrase, "rescan": False})["success"]
        assert device.rpc("wallet.encrypt", [password])["success"]
        owner = device.open_wallet(name, password)
        def enroll():
            result = device.call("rpc", method="wallet.orchard.enrollpreactivation", params=owner)
            if result.get("error_code") == "preactivation_enrollment_unavailable":
                return None
            if "error" in result:
                raise RuntimeError(str(result["error"]))
            return result
        enrolled = until(enroll, "prior SDK preactivation enrollment")
        assert enrolled["enrolled"] and enrolled["checkpoint_height"] == 101
        first = device.rpc("wallet.orchard.createaccount", dict(owner, account=0))["address"]
        if args.platform == "android":
            # The immutable older SDK cannot publish the historical journal
            # on Android. Exercise that operation on the candidate before
            # returning the same, still-unfunded wallet to the prior SDK.
            parent = miner.rpc("getbestblockhash")
            device.stop()
            device.start(new, "candidate-activation")
            sync()
        # The mobile client authenticates the activation catalog only after
        # the first Orchard header has its required descendant.
        miner.mine(destination_t)
        miner.mine(destination_t)
        sync()
        if args.platform == "android":
            activation = dict(parent=parent, tip=miner.rpc("getbestblockhash"),
                              height=miner.rpc("getblockcount"), **device.android.activation_journal(device.datadir))
            device.stop()
            device.start(prior, "prior-funding")
            sync()
        owner = device.open_wallet(name, password)
        for a in miner.accounts:
            miner.rpc("wallet.orchard.createaccount", {"account": a})
        payout = miner.rpc("wallet.orchard.getnewaddress", {"account": 3})["address"]
        fund(11, [{"address": first, "amount_una": 200000}, {"address": fixed_receive, "amount_una": 70000}])
        old_identity = identity(owner, 200000)
        if device.phase not in ("prior", "prior-funding"):
            raise ValueError("funded wallet was not verified on the prior SDK")
        funding = dict(txid=records[-1]["txid"], prior_sdk_sha256=reports[0]["sdk_sha256"],
                       owner_una=200000, recovery_una=70000)
        device.stop()
        device.start(new, "candidate")
        sync()
        owner = device.open_wallet(name, password)
        assert identity(owner, 200000) == old_identity
        pay(owner, 12, 190000)
        identity(owner, 0)
        checks["prior_funded_upgrade_and_spend"] = records[-1]["txid"]
        # This is a separate named wallet restored on the candidate. Run it
        # independently of the reverse cold-open so each exposes its own result.
        try:
            restored = "restored-seed"
            restore = device.rpc("wallet.restore", {"name": restored, "mnemonic": MNEMONIC, "rescan": False})
            assert restore["success"] and restore["orchard_account0_recovery"] == "automatic_after_unlock"
            assert device.rpc("wallet.encrypt", [password])["success"]
            assert device.rpc("wallet.unlock", [password, 3600])["success"]
            binding = device.binding(restored)
            restored_tip = miner.rpc("getbestblockhash")
            until(lambda: recovered_seed(device, restored, binding, restored_tip), "recover historical account zero", 360)
            assert identity(binding, 70000) == (fixed_key, fixed_receive, fixed_change)
            pay(binding, 15, 50000)
            change_tip = miner.rpc("getbestblockhash")
            until(lambda: recovered_seed(device, restored, binding, change_tip),
                  "recover the internal change from the confirmed old-note spend")
            seen = device.rpc("wallet.orchard.listreceived", dict(binding, account=0))["received"]
            assert any(r["txid"] == records[-1]["txid"] and r["scope"] == "internal" and
                       r["amount_una"] == 10000 and r["recipient_hex"] == change_receiver for r in seen)
            checks["seed_recovery_and_spend"] = records[-1]["txid"]
        except (RuntimeError, AssertionError, ValueError) as error:
            checks["seed_recovery_failure"] = str(error) or type(error).__name__
        owner = device.open_wallet(name, password)
        fund(13, [{"address": first, "amount_una": 120000}])
        identity(owner, 120000)
        device.stop()
        device.start(rollback, "rollback")
        sync()
        owner = device.open_wallet(name, password)
        assert identity(owner, 120000) == old_identity
        pay(owner, 14, 110000)
        identity(owner, 0)
        checks["rollback_spend"] = records[-1]["txid"]
        if "seed_recovery_failure" in checks:
            raise RuntimeError("independent fixed-seed recovery failed: " + checks["seed_recovery_failure"])
        (destination / "mobile-wallet.json").write_text(json.dumps(dict(platform=args.platform,
            target=args.serial, builds=reports, same_datadir=True, prior_funding=funding, candidate_activation=activation,
            checks=checks, transactions=records), indent=2) + "\n")
    except Exception as error:
        # Keep stage and failure details without uploading wallet files.
        failure = dict(platform=args.platform, phase=device.phase if device else "setup",
                       failure=type(error).__name__, reason=str(error), prior_funding=funding, candidate_activation=activation,
                       checks=checks, completed_transactions=records)
        report = destination / "mobile-failure.json"
        report.write_text(json.dumps(failure, indent=2) + "\n")
        try:
            if device is None and miner and miner.process is not None:
                node_log = miner.root / f"process-{miner.starts}.log"
                failure["host_startup"] = dict(exit_code=miner.process.poll(),
                    storage_upgraded="Shielded-state storage upgraded" in (node_log.read_text(errors="replace") if node_log.is_file() else ""),
                    rpc_cookie_present=any((miner.datadir / name).is_file() for name in (".cookie", "regtest/.cookie")))
            log = work / "device.log"
            if log.exists():
                # Keep actionable startup diagnostics; wallet data stays on the target.
                lines = log.read_text(errors="replace").splitlines()
                if device and args.platform == "android":
                    lines.extend(device.android.diagnostics())
                    failure["native_diagnostics"] = device.android.native_failure()
                failure["node_diagnostics"] = [line[:400] for line in lines if
                    re.search(r"\[(ERROR|FATAL)\]|refused|CANNOT LINK EXECUTABLE|Permission denied", line, re.I)
                    and not re.search(r"mnemonic|pass(word|phrase)|private key|seed phrase", line, re.I)][-12:]
            if device and device.process and device.transport_open and device.process.poll() is None:
                try:
                    info = device.rpc("getblockchaininfo", [])
                    failure["device_chain"] = {k: info[k] for k in ("blocks", "headers", "bestblockhash", "initialblockdownload") if k in info}
                    failure["expected_parent"] = miner.rpc("getbestblockhash")
                except (RuntimeError, ValueError, OSError, subprocess.SubprocessError):
                    pass
        except Exception as diagnostic_error:
            failure["diagnostic_error"] = type(diagnostic_error).__name__
        report.write_text(json.dumps(failure, indent=2) + "\n")
        raise
    finally:
        clean_wallets((bootstrap, peer, miner), device, work)

if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--platform", choices=("ios", "android"), required=True)
    ap.add_argument("--serial", required=True)
    for name in ("old-node", "new-node", "prior", "candidate", "rollback", "output"):
        ap.add_argument("--" + name, type=Path, required=True)
    run(ap.parse_args())
