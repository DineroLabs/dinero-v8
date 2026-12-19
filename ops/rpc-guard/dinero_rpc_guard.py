#!/usr/bin/env python3
"""Default-deny public JSON-RPC bridge for mobile wallet clients.

The loopback daemon credential is never returned to clients. Keep this method
list narrower than the daemon's authenticated RPC surface: the public bridge
is reachable by anyone who extracts the mobile app's bootstrap credential.
"""

import base64
import http.client
import http.server
import json
import os
import socketserver
import sys
import threading


LISTEN = ("127.0.0.1", int(os.environ.get("GUARD_PORT", "20990")))
UPSTREAM_HOST = os.environ.get("UPSTREAM_HOST", "127.0.0.1")
UPSTREAM_PORT = int(os.environ.get("UPSTREAM_PORT", "20998"))
MAX_BODY = 8 * 1024 * 1024

# Public chain observations used by the current mobile apps and the bridge
# health/proof clients. New methods require an explicit review and test.
ALLOWED_METHODS = frozenset({
    "blockchain.getblock", "blockchain.getblockchaininfo",
    "blockchain.getblockhash", "blockchain.getheaders",
    "blockchain.getibdprogress", "blockchain.getmininginfo",
    "blockchain.getproofupdates", "blockchain.orchard.range",
    "blockchain.orchard.statepoint", "blockchain.scantxoutset",
    "getaddressbalance", "getaddressbatch", "getaddresshistory",
    "getaddressmempool", "getbestblockhash", "getblock",
    "getblockchaininfo", "getblockcount", "getblockhash",
    "getblockheader", "getheaders", "getmempoolinfo",
    "getmininginfo", "getnetworkinfo", "getpeerinfo",
    "getrawtransaction", "getutreexocommitment", "getutreexoroots",
    "getutxoproofs_batch", "scantxoutset", "sendrawtransaction",
    "wallet.proofstatus", "wallet.snapshot", "wallet.getsyncstatus",
})


def allowed_call(call):
    if not isinstance(call, dict):
        return False
    method = call.get("method")
    if not isinstance(method, str) or method not in ALLOWED_METHODS:
        return False
    if method == "wallet.snapshot":
        # Without a scope, wallet.snapshot reads the bridge daemon's own
        # wallet, including its addresses and transaction history.
        params = call.get("params")
        if not isinstance(params, dict):
            return False
        addresses = params.get("addresses")
        if not isinstance(addresses, list) or not 1 <= len(addresses) <= 200:
            return False
        for entry in addresses:
            address = entry if isinstance(entry, str) else (
                entry.get("address") if isinstance(entry, dict) else None
            )
            if not isinstance(address, str) or not address.strip():
                return False
    return True


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError("duplicate JSON key")
        result[key] = value
    return result


def reject_constant(value):
    raise ValueError("non-JSON number")


def authorized_request(body):
    try:
        request = json.loads(body, object_pairs_hook=unique_object,
                             parse_constant=reject_constant)
    except (ValueError, UnicodeDecodeError):
        return None
    calls = request if isinstance(request, list) else [request]
    if not calls or any(not allowed_call(call) for call in calls):
        return None
    # Re-encode after checking. The daemon must see exactly the JSON object
    # whose method and parameters the guard approved, even if its parser
    # handles escapes or numeric forms differently from Python's parser.
    canonical = json.dumps(request, ensure_ascii=False, allow_nan=False,
                           separators=(",", ":")).encode("utf-8")
    if len(canonical) > MAX_BODY:
        return None
    return calls, canonical


def upstream_auth():
    credential = os.environ["RPC_AUTH"].encode("utf-8")
    return "Basic " + base64.b64encode(credential).decode("ascii")


class Handler(http.server.BaseHTTPRequestHandler):
    # Close each request instead of letting idle HTTP/1.1 keep-alive clients
    # occupy a worker indefinitely. Nginx can open a fresh loopback socket.
    protocol_version = "HTTP/1.0"

    def setup(self):
        super().setup()
        self.connection.settimeout(15)

    def log_message(self, fmt, *args):
        pass

    def reply(self, status, error):
        body = json.dumps({"result": None, "id": None, "error": error}).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        if self.path != "/":
            return self.reply(404, {"code": -32601, "message": "unknown path"})
        try:
            length = int(self.headers.get("Content-Length", ""))
        except ValueError:
            length = 0
        if not 0 < length <= MAX_BODY:
            return self.reply(413, {"code": -32600, "message": "bad request size"})
        body = self.rfile.read(length)
        approved = authorized_request(body)
        if approved is None:
            return self.reply(403, {"code": -32601, "message": "method not available on public RPC"})
        calls, canonical = approved
        methods = ",".join(call["method"] for call in calls)
        print(f"public_rpc methods={methods}", file=sys.stdout, flush=True)
        try:
            connection = http.client.HTTPConnection(UPSTREAM_HOST, UPSTREAM_PORT, timeout=60)
            connection.request("POST", "/", canonical, {
                "Authorization": upstream_auth(),
                "Content-Type": "application/json",
            })
            response = connection.getresponse()
            answer = response.read()
            connection.close()
        except OSError:
            return self.reply(502, {"code": -32603, "message": "node unavailable"})
        self.send_response(response.status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(answer)))
        self.end_headers()
        self.wfile.write(answer)


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True
    max_workers = 32

    def __init__(self, *args, **kwargs):
        self._slots = threading.BoundedSemaphore(self.max_workers)
        super().__init__(*args, **kwargs)

    def process_request(self, request, client_address):
        if not self._slots.acquire(blocking=False):
            try:
                request.sendall(
                    b"HTTP/1.0 503 Service Unavailable\r\n"
                    b"Content-Length: 0\r\nConnection: close\r\n"
                    b"Retry-After: 1\r\n\r\n"
                )
            except OSError:
                pass
            self.shutdown_request(request)
            return
        try:
            super().process_request(request, client_address)
        except BaseException:
            self._slots.release()
            raise

    def process_request_thread(self, request, client_address):
        try:
            super().process_request_thread(request, client_address)
        finally:
            self._slots.release()


if __name__ == "__main__":
    # Fail at startup if the daemon credential is absent. It must be supplied
    # by a root-readable environment file, never on the command line.
    upstream_auth()
    print(f"public_rpc_guard listening on {LISTEN[0]}:{LISTEN[1]}", flush=True)
    Server(LISTEN, Handler).serve_forever()
