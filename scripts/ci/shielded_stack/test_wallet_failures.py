from pathlib import Path
import queue
import socket
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, call

import mobile_wallet
import wallet_cycle
from wallet_cleanup import clean_wallets

class WalletFailures(unittest.TestCase):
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
