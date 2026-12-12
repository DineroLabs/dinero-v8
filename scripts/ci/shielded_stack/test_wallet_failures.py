from pathlib import Path
import queue
import tempfile
import unittest
from unittest.mock import Mock

import mobile_wallet
from wallet_cleanup import clean_wallets

class WalletFailures(unittest.TestCase):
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
