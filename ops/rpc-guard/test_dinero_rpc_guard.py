"""Public bridge policy and local HTTP forwarding tests (no real daemon)."""

import http.server
import importlib.util
import json
import os
from pathlib import Path
import socket
import threading
import unittest
import urllib.error
import urllib.request


spec = importlib.util.spec_from_file_location(
    "dinero_rpc_guard", Path(__file__).with_name("dinero_rpc_guard.py")
)
guard = importlib.util.module_from_spec(spec)
spec.loader.exec_module(guard)


class FakeDaemon(http.server.BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def do_POST(self):
        size = int(self.headers["Content-Length"])
        self.server.seen.append((self.rfile.read(size), self.headers["Authorization"]))
        answer = b'{"result":"forwarded","error":null,"id":1}'
        self.send_response(200)
        self.send_header("Content-Length", str(len(answer)))
        self.end_headers()
        self.wfile.write(answer)


class PublicGuardTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.old_auth = os.environ.get("RPC_AUTH")
        os.environ["RPC_AUTH"] = "test-user:test-password"
        cls.daemon = http.server.ThreadingHTTPServer(("127.0.0.1", 0), FakeDaemon)
        cls.daemon.seen = []
        guard.UPSTREAM_PORT = cls.daemon.server_port
        cls.bridge = guard.Server(("127.0.0.1", 0), guard.Handler)
        cls.daemon_thread = threading.Thread(target=cls.daemon.serve_forever, daemon=True)
        cls.bridge_thread = threading.Thread(target=cls.bridge.serve_forever, daemon=True)
        cls.daemon_thread.start()
        cls.bridge_thread.start()

    @classmethod
    def tearDownClass(cls):
        cls.bridge.shutdown()
        cls.daemon.shutdown()
        cls.bridge.server_close()
        cls.daemon.server_close()
        if cls.old_auth is None:
            os.environ.pop("RPC_AUTH", None)
        else:
            os.environ["RPC_AUTH"] = cls.old_auth

    def setUp(self):
        self.daemon.seen.clear()

    def post(self, value, path="/"):
        body = json.dumps(value).encode()
        request = urllib.request.Request(
            f"http://127.0.0.1:{self.bridge.server_port}{path}",
            data=body,
            headers={"Content-Type": "application/json"},
        )
        try:
            with urllib.request.urlopen(request, timeout=3) as response:
                return response.status, json.load(response)
        except urllib.error.HTTPError as error:
            with error:
                return error.code, json.load(error)

    def test_phone_history_and_broadcast_are_forwarded(self):
        for method in (
            "blockchain.getheaders", "blockchain.orchard.statepoint",
            "blockchain.orchard.range", "sendrawtransaction",
        ):
            with self.subTest(method=method):
                status, answer = self.post({"method": method, "params": [], "id": 1})
                self.assertEqual(status, 200)
                self.assertEqual(answer["result"], "forwarded")
        self.assertEqual(len(self.daemon.seen), 4)
        self.assertTrue(all(auth.startswith("Basic ") for _, auth in self.daemon.seen))

    def test_observed_bridge_read_contract_is_kept(self):
        # These names appeared in SJ/NA/EU1 guard logs on 2026-12-01 and
        # serve the current phone, chain-proof and bridge-health paths.
        methods = (
            "getaddressbalance", "getaddressbatch", "getblockchaininfo",
            "scantxoutset", "getpeerinfo", "getutreexocommitment",
            "getblockhash", "getblock", "getrawtransaction", "getheaders",
            "wallet.proofstatus", "blockchain.getproofupdates",
        )
        for method in methods:
            with self.subTest(method=method):
                self.assertTrue(guard.allowed_call({"method": method}))

    def test_new_or_privileged_methods_fail_closed(self):
        for method in (
            "wallet.create", "wallet.orchard.exportviewingkey", "stop",
            "initialize", "logs.recent", "market.listoffers", "new.future.rpc",
            "WALLET.CREATE", " wallet.create",
        ):
            with self.subTest(method=method):
                status, _ = self.post({"method": method, "params": [], "id": 1})
                self.assertEqual(status, 403)
        self.assertEqual(self.daemon.seen, [])

    def test_wallet_snapshot_must_name_phone_addresses(self):
        for params in ({}, [], {"addresses": []}, {"addresses": [""]}):
            with self.subTest(params=params):
                status, _ = self.post({"method": "wallet.snapshot", "params": params})
                self.assertEqual(status, 403)
        status, _ = self.post({
            "method": "wallet.snapshot",
            "params": {"addresses": [{"address": "din1ptest", "index": 0}]},
        })
        self.assertEqual(status, 200)
        self.assertEqual(len(self.daemon.seen), 1)

    def test_one_unsafe_batch_call_blocks_entire_batch(self):
        status, _ = self.post([
            {"method": "getblockchaininfo", "id": 1},
            {"method": "wallet.delete", "id": 2},
        ])
        self.assertEqual(status, 403)
        self.assertEqual(self.daemon.seen, [])

    def test_bad_shape_and_unknown_path_do_not_reach_daemon(self):
        for value in ([], [None], {"params": []}, {"method": 7}):
            with self.subTest(value=value):
                status, _ = self.post(value)
                self.assertEqual(status, 403)
        status, _ = self.post({"method": "getblockchaininfo"}, "/status")
        self.assertEqual(status, 404)
        self.assertEqual(self.daemon.seen, [])

    def test_duplicate_keys_and_non_json_numbers_are_refused(self):
        self.assertIsNone(guard.authorized_request(
            b'{"method":"wallet.create","method":"getblockchaininfo"}'
        ))
        self.assertIsNone(guard.authorized_request(
            b'{"method":"wallet.snapshot","params":{"addresses":[],"addresses":["din1p"]}}'
        ))
        self.assertIsNone(guard.authorized_request(
            b'{"method":"getblockchaininfo","params":[NaN]}'
        ))

    def test_busy_bridge_bounds_workers_and_returns_retryable_error(self):
        entered = threading.Event()
        release = threading.Event()

        class PausingHandler(guard.Handler):
            def do_POST(self):
                entered.set()
                release.wait(timeout=3)
                self.reply(200, None)

        class OneSlotServer(guard.Server):
            max_workers = 1

        bridge = OneSlotServer(("127.0.0.1", 0), PausingHandler)
        worker = threading.Thread(target=bridge.serve_forever, daemon=True)
        worker.start()
        first = None
        second = None
        try:
            first = socket.create_connection(("127.0.0.1", bridge.server_port))
            first.sendall(b"POST / HTTP/1.0\r\nContent-Length: 2\r\n\r\n{}")
            self.assertTrue(entered.wait(timeout=2))

            second = socket.create_connection(("127.0.0.1", bridge.server_port))
            second.settimeout(2)
            second.sendall(b"POST / HTTP/1.0\r\nContent-Length: 2\r\n\r\n{}")
            answer = second.recv(256)
            self.assertIn(b"503 Service Unavailable", answer)
            self.assertIn(b"Retry-After: 1", answer)
        finally:
            release.set()
            if first is not None:
                first.close()
            if second is not None:
                second.close()
            bridge.shutdown()
            bridge.server_close()
            worker.join(timeout=2)


if __name__ == "__main__":
    unittest.main()
