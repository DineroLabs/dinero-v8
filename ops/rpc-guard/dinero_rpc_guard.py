#!/usr/bin/env python3
"""Public JSON-RPC guard for dinerod, used by the DineroDPI wallet apps.

It sits between nginx and dinerod: it passes on only the methods listed in
ALLOWED, paces requests, logs the method names, and is the only holder of the
RPC credentials on the public path.
"""
import base64
import http.client
import http.server
import json
import os
import re
import socketserver
import sys
import threading
import time

LISTEN = ("127.0.0.1", int(os.environ.get("GUARD_PORT", "20990")))
UPSTREAM_HOST = os.environ.get("UPSTREAM_HOST", "127.0.0.1")
UPSTREAM_PORT = int(os.environ.get("UPSTREAM_PORT", "20998"))
AUTH = "Basic " + base64.b64encode(os.environ["RPC_AUTH"].encode()).decode()
MAX_BODY = 512 * 1024  # a signed payment with many inputs is sent as hex

# Only these methods are public. They read the chain and the waiting payments, or
# hand in a payment the sender has already signed: no wallet of this server, no
# file, no log, no node control. Anything not listed is refused, including methods
# added to the node later. Names are compared exactly.
_CHAIN = ("getblockchaininfo", "getblockhash", "getblock", "getblockheader", "getblockcount",
          "getbestblockhash", "getutreexocommitment", "getmininginfo", "getchaintips",
          "getibdprogress", "getsynchealth", "getproofupdates",
          # The phone apps: balances and history of the addresses they name, block
          # headers, and compact filters.
          "getaddressbatch", "getaddressbalance", "getaddresshistory", "getaddressmempool",
          "scantxoutset", "getheaders", "getblockfilters", "getcheckpoints", "getutreexoroots")
ALLOWED = frozenset(_CHAIN) | frozenset("blockchain." + m for m in _CHAIN) | frozenset({
    "getrawtransaction", "getmempoolinfo", "getnetworkinfo", "getpeerinfo", "getdaemonstatus",
    "getrawmempool", "getmempoolentry", "testmempoolaccept", "sendrawtransaction",
    "wallet.proofstatus",  # compares a root sent by the caller with the chain's
    "daemon.shieldedstatehash", "reorg.status", "rpc.version", "network.getrelayservice",
})
MAX_BATCH = 20
MAX_ADDRESSES = 100
# Requests are paced for each client and for the node. A client that asks fast waits for
# its turn, and is refused only when that would take longer than MAX_WAIT seconds.
CLIENT_PER_SECOND = float(os.environ.get("CLIENT_PER_SECOND", "20"))
CLIENT_AT_ONCE = 40
NODE_PER_SECOND = float(os.environ.get("NODE_PER_SECOND", "40"))
NODE_AT_ONCE = 60
MAX_WAIT = 5.0
# Searches have a limit of their own.
SEARCHES_PER_MINUTE = int(os.environ.get("SEARCHES_PER_MINUTE", "600"))
SEARCHES = frozenset(p + m for p in ("", "blockchain.") for m in (
    "scantxoutset", "getaddressbatch", "getaddresshistory")) | {"wallet.snapshot"}
_lock = threading.Lock()
_searches = {}
_turns = {}
_node_calls = threading.BoundedSemaphore(100)


def denied(method):
    return method not in ALLOWED and method != "wallet.snapshot"


def named_addresses_only(params):
    """The parameters of wallet.snapshot, rebuilt so that it can only answer for the
    addresses the caller names, never for a wallet of this server. Returns None
    when the request must be refused."""
    if not isinstance(params, dict) or not isinstance(params.get("addresses"), list):
        return None
    if not 1 <= len(params["addresses"]) <= MAX_ADDRESSES:
        return None
    rows = []
    for item in params["addresses"]:
        row = {"address": item} if isinstance(item, str) else item
        if not isinstance(row, dict) or not isinstance(row.get("address"), str):
            return None
        if not re.fullmatch("[0-9a-z]{20,120}", row["address"]):
            return None
        rows.append({k: v for k, v in row.items() if (k == "address" or k == "path" and isinstance(v, str)
                     or k in ("account", "change", "index") and type(v) is int)})
    clean = {"addresses": rows}
    for key in ("history_count", "funded_address_limit"):
        if type(params.get(key)) is int:
            clean[key] = max(1, min(200, params[key]))
    if isinstance(params.get("current_address"), str):
        clean["current_address"] = params["current_address"]
    return clean


def too_many_searches(client, methods):
    """Fixed one-minute window per client address; the table is bounded."""
    count = sum(m in SEARCHES for m in methods)
    if not count:
        return False
    minute = int(time.time() // 60)
    with _lock:
        if len(_searches) > 10000 or any(v[0] != minute for v in list(_searches.values())[:1]):
            for key in [k for k, v in _searches.items() if v[0] != minute]:
                del _searches[key]
        used = _searches.get(client, (minute, 0))
        used = (minute, (used[1] if used[0] == minute else 0) + count)
        if client in _searches or len(_searches) <= 10000:
            _searches[client] = used
        return used[1] > SEARCHES_PER_MINUTE


def wait_for_turn(who, calls, per_second, at_once):
    """Sleeps until `who` may go on; False when that would take longer than MAX_WAIT."""
    now = time.monotonic()
    with _lock:
        if len(_turns) > 10000:
            for key in [k for k, v in _turns.items() if v < now]:
                del _turns[key]
        # The time at which everything asked so far is paid for at `per_second`.
        paid = max(_turns.get(who, 0.0), now) + calls / per_second
        wait = paid - now - at_once / per_second
        if wait > MAX_WAIT:
            return False
        _turns[who] = paid
    if wait > 0:
        time.sleep(wait)
    return True


def log(line):
    sys.stdout.write(line + "\n")
    sys.stdout.flush()


class Handler(http.server.BaseHTTPRequestHandler):
    # One request for each connection, as nginx asks by default. What follows a refused
    # request must not be read as the next one.
    protocol_version = "HTTP/1.0"

    def log_message(self, fmt, *args):
        pass

    def reply(self, status, body):
        data = json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_POST(self):
        client = self.headers.get("X-Real-IP", self.client_address[0])
        length = int(self.headers.get("Content-Length") or 0)
        if length <= 0 or length > MAX_BODY:
            return self.reply(413, {"error": {"code": -32600, "message": "bad request size"}})
        raw = self.rfile.read(length)
        try:
            req = json.loads(raw)
        except ValueError:
            return self.reply(400, {"error": {"code": -32700, "message": "parse error"}})
        calls = req if isinstance(req, list) else [req]
        if not calls or len(calls) > MAX_BATCH:
            return self.reply(400, {"error": {"code": -32600, "message": "bad batch size"}})
        methods = []
        for call in calls:
            method = call.get("method") if isinstance(call, dict) else None
            if not isinstance(method, str):
                return self.reply(400, {"error": {"code": -32600, "message": "invalid request"}})
            methods.append(method)
        blocked = [m for m in methods if denied(m)]
        for call in calls:
            if call["method"] == "wallet.snapshot":
                call["params"] = named_addresses_only(call.get("params"))
                if call["params"] is None:
                    blocked.append("wallet.snapshot without addresses")
        log("rpc client=%s methods=%s%s" % (client, ",".join(m[:60].encode("ascii", "replace").decode().replace("\n", "?").replace("\r", "?") for m in methods),
                                            " DENIED" if blocked else ""))
        if blocked:
            return self.reply(403, {"result": None, "id": None, "error": {
                "code": -32601, "message": "method not available on public RPC: " + blocked[0]}})
        if (too_many_searches(client, methods)
                or not wait_for_turn(client, len(methods), CLIENT_PER_SECOND, CLIENT_AT_ONCE)
                or not wait_for_turn("node", 1, NODE_PER_SECOND, NODE_AT_ONCE)):
            return self.reply(429, {"error": {"code": -32005, "message": "too many requests"}})
        # The payment is already signed, so it goes to the relay call, which has nothing
        # to do with a wallet of this server.
        for call in calls:
            if call["method"] == "sendrawtransaction":
                call["method"] = "mempool.sendrawtransaction"
        # Forward what was checked, not the caller's own bytes.
        raw = json.dumps(req).encode()
        if not _node_calls.acquire(timeout=MAX_WAIT):
            return self.reply(503, {"error": {"code": -32005, "message": "busy, try again"}})
        try:
            conn = http.client.HTTPConnection(UPSTREAM_HOST, UPSTREAM_PORT, timeout=60)
            conn.request("POST", "/", raw, {"Authorization": AUTH,
                                            "Content-Type": "application/json"})
            resp = conn.getresponse()
            body = resp.read()
            conn.close()
        except OSError:
            return self.reply(502, {"error": {"code": -32603, "message": "node unavailable"}})
        finally:
            _node_calls.release()
        self.send_response(resp.status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True
    request_queue_size = 128


if __name__ == "__main__":
    log("dinero-rpc-guard listening on %s:%d -> %s:%d" % (LISTEN + (UPSTREAM_HOST, UPSTREAM_PORT)))
    Server(LISTEN, Handler).serve_forever()
