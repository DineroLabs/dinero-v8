from pathlib import Path
import queue
import socket
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, call, patch

import mobile_wallet
import wallet_cycle
from wallet_cleanup import clean_wallets

class WalletFailures(unittest.TestCase):
    def test_mining_waits_only_for_the_job_that_is_not_ready_yet(self):
        def refusal(message):
            return wallet_cycle.RpcError("mining.getjob", method="mining.getjob",
                                         error={"code": -32603, "message": message})

        miner = object.__new__(wallet_cycle.WalletMiner)
        found = (102, {"job_id": "1", "nonce": 0}, "a" * 64)
        with patch.object(wallet_cycle.Miner, "solve", return_value=found) as solve:
            miner.rpc = Mock(side_effect=[refusal(wallet_cycle.NO_JOB_YET), {"job_id": "0"}])
            self.assertEqual(miner.solve("address"), found)
            self.assertEqual(miner.rpc.call_args_list, [call("mining.getjob", {"address": "address"})] * 2)
            solve.assert_called_once_with("address")
            solve.reset_mock()
            miner.rpc = Mock(side_effect=refusal("Selected mining parent unavailable"))
            with self.assertRaisesRegex(RuntimeError, "mining.getjob"):
                miner.solve("address")
            miner.rpc.assert_called_once()
            solve.assert_not_called()

    def test_core_waits_for_unlock_recovery_then_checks_the_tip(self):
        wallet = Mock(wallet="restored")
        tip = "a" * 64
        info = {"walletname": wallet.wallet}
        pending = dict(info, orchard_account0_recovery={"state": "in_progress"})
        done = {"complete": True, "generated": False, "checkpoint_hash": tip}
        wallet.rpc.side_effect = [pending, info, done]
        self.assertFalse(wallet_cycle.restored_at_tip(wallet, tip))
        wallet.rpc.assert_called_once_with("wallet.getwalletinfo", [])
        self.assertTrue(wallet_cycle.restored_at_tip(wallet, tip))
        self.assertEqual(wallet.rpc.call_args_list[-1], call("wallet.orchard.recoveraccount0", {}))

    def test_core_recovery_does_not_mask_errors_or_wrong_results(self):
        wallet = Mock(wallet="restored")
        info = {"walletname": wallet.wallet}
        tip = "a" * 64
        for status in ({"walletname": "other"},
                       dict(info, orchard_account0_recovery={"state": "waiting_for_unlock"})):
            wallet.rpc.side_effect = [status]
            with self.assertRaises(ValueError):
                wallet_cycle.restored_at_tip(wallet, tip)
        done = {"complete": True, "generated": False, "checkpoint_hash": tip}
        for result in (dict(done, complete=False), dict(done, generated=True),
                       dict(done, checkpoint_hash="b" * 64)):
            wallet.rpc.side_effect = [info, result]
            with self.assertRaisesRegex(ValueError, "expected tip"):
                wallet_cycle.restored_at_tip(wallet, tip)
        wallet.rpc.side_effect = [info, RuntimeError("history unavailable")]
        with self.assertRaisesRegex(RuntimeError, "history unavailable"):
            wallet_cycle.restored_at_tip(wallet, tip)

    def test_core_upgrades_the_wallet_index_offline_and_reopens_the_same_wallet(self):
        tip = "a" * 64
        command = ["/bins/fixture", "--fixture-upgrade-wallet-index-v3", "--datadir=/folder"]

        def stopped_node():
            wallet = Mock(wallet="restored", password="secret", binary="/bins/fixture", datadir=Path("/folder"))
            steps = Mock()
            wallet.stop, wallet.start = steps.stop, steps.start

            def wait(ready, label, seconds):
                while not ready():
                    pass
            wallet.wait.side_effect = wait
            return wallet, steps

        def refusal(message):
            return wallet_cycle.RpcError("wallet.getwalletinfo", method="wallet.getwalletinfo",
                                         error={"code": -32603, "message": message})

        wallet, steps = stopped_node()
        reopened = [tip, {"success": True}, {"success": True, "recovery_mode": "owner_scoped_async"}, tip]
        wallet.rpc.side_effect = [*reopened, refusal(wallet_cycle.CATCHING_UP), {"walletname": "restored"}]
        with patch.object(wallet_cycle.subprocess, "run", steps.upgrade):
            wallet_cycle.upgrade_wallet_index(wallet)
        self.assertEqual(steps.mock_calls, [call.stop(), call.upgrade(command, check=True, timeout=120), call.start()])
        self.assertEqual(wallet.rpc.call_args_list, [
            call("getbestblockhash"), call("wallet.open", ["restored"]),
            call("wallet.unlock", ["secret", 3600]), call("getbestblockhash"),
            call("wallet.getwalletinfo", []), call("wallet.getwalletinfo", [])])
        wallet.refresh_wallet_binding.assert_called_once_with()

        # Only the node's own catch-up answer is waited out.
        wallet, steps = stopped_node()
        wallet.rpc.side_effect = [*reopened, refusal("Wallet index upgrade required")]
        with patch.object(wallet_cycle.subprocess, "run", steps.upgrade):
            with self.assertRaisesRegex(wallet_cycle.RpcError, "wallet.getwalletinfo"):
                wallet_cycle.upgrade_wallet_index(wallet)

        # A failed upgrade is the failure: the node is not started on that folder.
        wallet, steps = stopped_node()
        wallet.rpc.side_effect = [tip]
        steps.upgrade.side_effect = subprocess.CalledProcessError(1, command)
        with patch.object(wallet_cycle.subprocess, "run", steps.upgrade):
            with self.assertRaises(subprocess.CalledProcessError):
                wallet_cycle.upgrade_wallet_index(wallet)
        steps.start.assert_not_called()

        for unlocked, after in (({"success": True, "recovery_mode": "upgrade_required"}, tip),
                                ({"success": False}, tip),
                                ({"success": True}, "b" * 64)):
            wallet, steps = stopped_node()
            wallet.rpc.side_effect = [tip, {"success": True}, unlocked, after]
            with patch.object(wallet_cycle.subprocess, "run", steps.upgrade):
                with self.assertRaisesRegex(ValueError, "wallet index upgrade"):
                    wallet_cycle.upgrade_wallet_index(wallet)

    def test_seed_recovery_requires_the_restored_wallet_and_authenticated_tip(self):
        device = Mock()
        binding = {"wallet_binding": "recorded-test-binding"}
        tip = "a" * 64
        busy = {"error": "history unavailable", "error_code": "account0_recovery_unavailable"}
        done = {"complete": True, "generated": False, "checkpoint_hash": tip}
        device.call.side_effect = [busy, done]
        device.rpc.return_value = {"walletname": "restored", "orchard_account0_recovery": {"state": "in_progress"}}
        self.assertFalse(mobile_wallet.recovered_seed(device, "restored", binding, tip))
        self.assertEqual(mobile_wallet.recovered_seed(device, "restored", binding, tip), done)
        for info in ({"walletname": "other", "orchard_account0_recovery": {"state": "in_progress"}},
                     {"walletname": "restored"}):
            device.call.side_effect = [busy]
            device.rpc.return_value = info
            with self.assertRaisesRegex(RuntimeError, "history unavailable"):
                mobile_wallet.recovered_seed(device, "restored", binding, tip)
        # The wallet's own recovery can end between the refusal and the next question.
        shown = {"walletname": "restored", "orchard_account0_recovery": {"state": "in_progress"}}
        device.rpc.side_effect = lambda *_: dict(shown)
        def finished_meanwhile(*_, **__):
            shown.pop("orchard_account0_recovery")
            return busy
        device.call.side_effect = finished_meanwhile
        self.assertFalse(mobile_wallet.recovered_seed(device, "restored", binding, tip))
        device.call.side_effect = [done]
        self.assertEqual(mobile_wallet.recovered_seed(device, "restored", binding, tip), done)
        # A wallet that still reads the newest blocks says so. Any other error is one.
        device.rpc.side_effect = RuntimeError("wallet.getwalletinfo: " + wallet_cycle.CATCHING_UP)
        self.assertFalse(mobile_wallet.recovered_seed(device, "restored", binding, tip))
        device.rpc.side_effect = RuntimeError("wallet.getwalletinfo: No active wallet")
        with self.assertRaisesRegex(RuntimeError, "No active wallet"):
            mobile_wallet.recovered_seed(device, "restored", binding, tip)
        device.rpc.side_effect = lambda *_: {"walletname": "restored"}
        for result in (dict(done, generated=True), dict(done, checkpoint_hash="b" * 64)):
            device.call.side_effect = [result]
            with self.assertRaisesRegex(ValueError, "origin or chain tip"):
                mobile_wallet.recovered_seed(device, "restored", binding, tip)

    @unittest.skipIf(sys.platform == "win32", "Android rehearsal hosts are Linux or macOS")
    def test_android_relay_exits_cleanly_after_stop_while_host_stdin_is_open(self):
        relay = Path(__file__).with_name("android_fixture.py")
        with socket.socket() as server:
            server.bind(("127.0.0.1", 0))
            server.listen()
            server.settimeout(8)
            with subprocess.Popen([sys.executable, relay, str(server.getsockname()[1])],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as proc:
                try:
                    peer, _ = server.accept()
                    with peer, peer.makefile("rb") as commands:
                        peer.settimeout(8)
                        peer.sendall(b"DINERO-FIXTURE-1\n")
                        proc.stdin.write(b'{"op":"stop"}\n')
                        proc.stdin.flush()
                        self.assertEqual(commands.readline(), b'{"op":"stop"}\n')
                        peer.sendall(b"DINERO_REPLY 0\n")
                    status = proc.wait(timeout=8)
                    self.assertEqual(status, 0, proc.stderr.read())
                    self.assertEqual(proc.stdout.read(), b"DINERO_REPLY 0\n")
                finally:
                    if proc.poll() is None:
                        proc.kill()

    def test_dead_transport_cannot_consume_a_late_reply(self):
        for failure in (queue.Empty(), BrokenPipeError()):
            device = mobile_wallet.Device.__new__(mobile_wallet.Device)
            device.process, device.answers = Mock(), Mock()
            device.transport_open = True
            if isinstance(failure, queue.Empty):
                device.answers.get.side_effect = [failure, "late"]
            else:
                device.process.stdin.flush.side_effect = failure
            with self.assertRaises((TimeoutError, ConnectionError)):
                device.call("rpc", method="getblockcount")
            with self.assertRaises(ConnectionError):
                device.call("rpc", method="getblockchaininfo")
            self.assertEqual(device.process.stdin.write.call_count, 1)

    def test_cleanup_reaps_every_node_removes_wallets_and_preserves_the_primary_failure(self):
        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp) / "work"
            work.mkdir()
            nodes = []
            for i in range(2):
                root = Path(temp) / str(i)
                root.mkdir()
                (root / "wallet").touch()
                node = Mock(root=root)
                node.process.poll.return_value = None
                node.stop.side_effect = AssertionError("stop failed")
                nodes.append(node)
            device = Mock()
            device.close.side_effect = BrokenPipeError("driver closed")
            with self.assertRaisesRegex(ValueError, "original wallet failure"):
                try:
                    raise ValueError("original wallet failure")
                finally:
                    clean_wallets(nodes, device, work)
            for node in nodes:
                node.process.kill.assert_called_once()
                node.process.wait.assert_called_once()
            self.assertEqual(list(Path(temp).iterdir()), [])
