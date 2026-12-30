"""Public RPC guard: policy, forwarding and pacing tests (no real daemon)."""

import http.client
import http.server
import importlib.util
import json
import os
from pathlib import Path
import socket
import threading
import time
import unittest
import urllib.error
import urllib.request

os.environ["RPC_AUTH"] = "test-user:test-password"
spec = importlib.util.spec_from_file_location(
    "dinero_rpc_guard", Path(__file__).with_name("dinero_rpc_guard.py")
)
guard = importlib.util.module_from_spec(spec)
spec.loader.exec_module(guard)

ADDRESS = "din1p" + "q" * 58


class QuietServer(http.server.ThreadingHTTPServer):
    daemon_threads = True
    request_queue_size = 256


class FakeDaemon(http.server.BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def answer(self, status, body):
        self.send_response(status)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        with self.server.lock:
            self.server.seen.append((body, self.headers["Authorization"]))
            now = time.monotonic()
            self.server.left = min(100.0, self.server.left + (now - self.server.last) * 50)
            self.server.last = now
            limited = self.server.limited and self.server.left < 1
            self.server.left -= not limited
            self.server.refused += limited
        if limited:
            return self.answer(429, b"")
        self.answer(200, b'{"result":"forwarded","error":null,"id":1}')


class GuardTest(unittest.TestCase):
    limits = {"CLIENT_PER_SECOND": 1e6, "NODE_PER_SECOND": 1e6, "SEARCHES_PER_MINUTE": 10**6}

    def setUp(self):
        self.addCleanup(vars(guard).update, {
            key: getattr(guard, key)
            for key in ("UPSTREAM_PORT", "CLIENT_PER_SECOND", "NODE_PER_SECOND", "SEARCHES_PER_MINUTE", "log")
        })
        vars(guard).update(self.limits, log=lambda line: None)
        guard._turns.clear()
        guard._searches.clear()
        self.daemon = QuietServer(("127.0.0.1", 0), FakeDaemon)
        self.daemon.seen, self.daemon.lock = [], threading.Lock()
        self.daemon.limited, self.daemon.refused = False, 0
        self.daemon.left, self.daemon.last = 100.0, time.monotonic()
        guard.UPSTREAM_PORT = self.daemon.server_port
        self.bridge = guard.Server(("127.0.0.1", 0), guard.Handler)
        for server in (self.daemon, self.bridge):
            threading.Thread(target=server.serve_forever, daemon=True).start()
            self.addCleanup(server.server_close)
            self.addCleanup(server.shutdown)

    def post(self, value, client="192.0.2.1"):
        body = value if isinstance(value, bytes) else json.dumps(value).encode()
        request = urllib.request.Request(
            f"http://127.0.0.1:{self.bridge.server_port}/", body, {"X-Real-IP": client})
        try:
            with urllib.request.urlopen(request, timeout=20) as response:
                return response.status
        except urllib.error.HTTPError as error:
            with error:
                return error.code

    def forwarded(self):
        """What reached the node, as a list of calls for each request."""
        requests = [json.loads(body) for body, _ in self.daemon.seen]
        return [r if isinstance(r, list) else [r] for r in requests]


class PolicyTests(GuardTest):
    def test_calls_of_the_wallet_apps_are_forwarded(self):
        methods = (
            "getblockchaininfo", "getblockcount", "getblockhash", "getblock", "blockchain.getblock",
            "getrawtransaction", "getpeerinfo", "getdaemonstatus", "getutreexocommitment",
            "blockchain.getutreexoroots", "blockchain.getheaders", "blockchain.getblockfilters",
            "getcheckpoints", "getaddressbalance", "getaddressbatch", "getaddresshistory",
            "getaddressmempool", "scantxoutset", "blockchain.scantxoutset", "getrawmempool",
            "getmempoolentry", "testmempoolaccept", "wallet.proofstatus",
        )
        for method in methods:
            with self.subTest(method=method):
                self.assertEqual(self.post({"method": method, "params": [], "id": 1}), 200)
        self.assertEqual([calls[0]["method"] for calls in self.forwarded()], list(methods))
        self.assertTrue(all(auth.startswith("Basic ") for _, auth in self.daemon.seen))

    def test_everything_else_is_refused(self):
        for method in (
            "stop", "initialize", "logs.recent", "new.future.rpc", "wallet.create",
            "wallet.getbalance", "wallet.getnewaddress", "wallet.listunspent",
            "wallet.sendtoaddress", "wallet.sendrawtransaction", "wallet.getsnapshot",
            "wallet.orchard.exportviewingkey", "mempool.sendrawtransaction",
            "GETBLOCKCOUNT", " getblockcount", "getblockcount\n", "",
        ):
            with self.subTest(method=method):
                self.assertEqual(self.post({"method": method, "params": [], "id": 1}), 403)
        self.assertEqual(self.daemon.seen, [])

    def test_one_refused_call_refuses_the_whole_batch(self):
        for other in ({"method": "stop"}, {"method": "wallet.snapshot", "params": []}):
            with self.subTest(other=other):
                self.assertEqual(self.post([{"method": "getblockcount"}, other]), 403)
        self.assertEqual(self.daemon.seen, [])

    def test_bad_requests_do_not_reach_the_node(self):
        for value, status in (
            (b"{", 400), ([], 400), ([None], 400), ({"params": []}, 400), ({"method": 7}, 400),
            ([{"method": "getblockcount"}] * 21, 400),
        ):
            with self.subTest(value=str(value)[:40]):
                self.assertEqual(self.post(value), status)
        # Refused by its announced size, before the body is read.
        connection = http.client.HTTPConnection("127.0.0.1", self.bridge.server_port, timeout=20)
        self.addCleanup(connection.close)
        connection.putrequest("POST", "/")
        connection.putheader("Content-Length", str(guard.MAX_BODY + 1))
        connection.endheaders()
        self.assertEqual(connection.getresponse().status, 413)
        self.assertEqual(self.daemon.seen, [])

    def test_a_connection_carries_one_request(self):
        inner = b'{"method":"getblockcount"}'
        second = b"POST / HTTP/1.1\r\nHost: x\r\nContent-Length: %d\r\n\r\n%s" % (len(inner), inner)
        for name, length, status in (
            ("nothing announced", 0, b"413"), ("too large", guard.MAX_BODY + 1, b"413"),
        ):
            with self.subTest(name):
                with socket.create_connection(("127.0.0.1", self.bridge.server_port), timeout=20) as client:
                    client.sendall(b"POST / HTTP/1.1\r\nHost: x\r\nContent-Length: %d\r\n\r\n" % length + second)
                    answer = b""
                    try:
                        while part := client.recv(4096):
                            answer += part
                    except ConnectionResetError:  # closed with the rest unread
                        pass
                self.assertEqual(answer.count(b"HTTP/1."), 1)
                self.assertEqual(answer.split()[1], status)
        self.assertEqual(self.daemon.seen, [])

    def test_the_node_sees_what_was_checked(self):
        self.assertEqual(self.post(b'{"method":"stop","method":"getblockcount"}'), 200)
        self.assertNotIn(b"stop", self.daemon.seen[0][0])


class PaymentTests(GuardTest):
    def test_signed_payment_goes_to_the_relay_call(self):
        self.assertEqual(
            self.post({"id": 7, "method": "sendrawtransaction", "params": ["0a", 0.1]}), 200)
        self.assertEqual(self.post([
            {"method": "getblockcount", "params": []},
            {"method": "sendrawtransaction", "params": ["0a"]},
        ]), 200)
        self.assertEqual(self.forwarded(), [
            [{"id": 7, "method": "mempool.sendrawtransaction", "params": ["0a", 0.1]}],
            [{"method": "getblockcount", "params": []},
             {"method": "mempool.sendrawtransaction", "params": ["0a"]}],
        ])

    def test_payment_with_many_inputs_fits(self):
        self.assertEqual(self.post({"method": "sendrawtransaction", "params": ["00" * 200000]}), 200)


class SnapshotTests(GuardTest):
    def test_only_named_addresses_are_passed_on(self):
        row = {"address": ADDRESS, "path": "m/86", "account": 0, "change": 1, "index": 2}
        self.assertEqual(self.post({"method": "wallet.snapshot", "params": {
            "addresses": [{**row, "x": "y"}, ADDRESS], "history_count": 999,
            "wallet": "node", "current_address": ADDRESS,
        }}), 200)
        self.assertEqual(self.forwarded()[0][0]["params"], {
            "addresses": [row, {"address": ADDRESS}], "history_count": 200,
            "current_address": ADDRESS,
        })

    def test_without_valid_addresses_it_is_refused(self):
        for params in (
            None, [], [20, 20], {}, "x", {"history_count": 20}, {"addresses": []},
            {"addresses": ADDRESS}, {"addresses": [1]}, {"addresses": [""]},
            {"addresses": [ADDRESS, {}]}, {"addresses": [{"address": 1}]},
            {"addresses": [ADDRESS + "\n"]}, {"addresses": [ADDRESS] * 101},
        ):
            with self.subTest(params=str(params)[:40]):
                self.assertEqual(self.post({"method": "wallet.snapshot", "params": params}), 403)
        self.assertEqual(self.post({"method": "wallet.snapshot"}), 403)
        repeated = '{"method":"wallet.snapshot","params":{"addresses":["%s"],"addresses":[]}}'
        self.assertEqual(self.post((repeated % ADDRESS).encode()), 403)
        self.assertEqual(self.daemon.seen, [])


class SearchLimitTests(GuardTest):
    limits = {**GuardTest.limits, "SEARCHES_PER_MINUTE": 5}

    def setUp(self):
        super().setUp()
        while time.time() % 60 > 50:  # the count starts again with every full minute
            time.sleep(1)

    def test_searches_have_a_limit_of_their_own(self):
        search = {"method": "blockchain.scantxoutset"}
        self.assertEqual([self.post(search) for _ in range(6)], [200] * 5 + [429])
        self.assertEqual(self.post({"method": "getaddressbalance"}), 200)
        self.assertEqual(self.post(search, "192.0.2.2"), 200)
        self.assertEqual(self.post([{"method": "getaddressbatch"}] * 6, "192.0.2.3"), 429)
        snapshot = {"method": "wallet.snapshot", "params": {"addresses": [ADDRESS]}}
        self.assertEqual([self.post(snapshot, "192.0.2.4") for _ in range(6)][-1], 429)


class PacingTests(GuardTest):
    limits = {}  # the real ones

    def setUp(self):
        super().setUp()
        self.daemon.limited = True

    def many(self, count, client, apart=0):
        results = []

        def one():
            try:
                results.append(self.post({"method": "getaddressbalance"}, client))
            except OSError as error:
                results.append(repr(error))
        threads = [threading.Thread(target=one) for _ in range(count)]
        for thread in threads:
            thread.start()
            time.sleep(apart)
        return results, threads

    def test_a_busy_client_waits_and_others_do_not(self):
        began = time.monotonic()
        busy, threads = self.many(120, "192.0.2.2")
        time.sleep(0.3)
        started = time.monotonic()
        self.assertEqual(self.post({"method": "getaddressbalance"}, "192.0.2.3"), 200)
        self.assertLess(time.monotonic() - started, 1.5)
        self.assertTrue(any(thread.is_alive() for thread in threads))
        for thread in threads:
            thread.join()
        self.assertEqual(busy, [200] * 120)
        # 40 at once and then 20 a second: the last of 120 waits about four seconds.
        self.assertGreater(time.monotonic() - began, 3)
        self.assertEqual(self.daemon.refused, 0)

    def test_many_clients_together_do_not_overload_the_node(self):
        groups = [self.many(45, f"192.0.2.{n}", apart=0.002) for n in range(2, 6)]
        for results, threads in groups:
            for thread in threads:
                thread.join()
            self.assertEqual(results, [200] * 45)
        self.assertEqual(self.daemon.refused, 0)

    def test_far_too_many_are_refused_and_none_is_dropped(self):
        results, threads = self.many(400, "192.0.2.2", apart=0.002)
        for thread in threads:
            thread.join()
        self.assertEqual(set(results), {200, 429})
        # 40 at once and 20 for each second of waiting, which is five at most.
        self.assertGreaterEqual(results.count(200), 130)
        self.assertLessEqual(results.count(200), 200)
        self.assertEqual(self.daemon.refused, 0)


if __name__ == "__main__":
    unittest.main()
