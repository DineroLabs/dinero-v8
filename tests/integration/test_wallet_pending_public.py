#!/usr/bin/env python3
"""Exercise the optional pending public reading with two disposable regtest wallets."""
import shutil
import subprocess
import sys

from test_orchard_daemon_wallet_cycle import Node, RpcError


def main():
    if not __debug__:
        raise RuntimeError("This regtest requires Python assertions")
    node = Node(sys.argv[1], sys.argv[2])

    def create(name):
        created = node.rpc("wallet.createhd", [name, 12, "", node.password])
        assert created["success"]
        created.clear()
        node.rpc("wallet.unlock", [node.password, 3600])
        return node.rpc("wallet.getnewaddress", ["taproot", "pending"])["address"]

    def select(name):
        node.rpc("wallet.open", {"name": name})
        node.rpc("wallet.unlock", [node.password, 3600])

    def balance(name):
        def ready():
            nonlocal reply
            try:
                reply = node.raw("wallet.getbalance", {"include_pending_public": True})
            except RpcError as exc:
                if exc.code == -32603 and exc.rpc_message == "Legacy transparent wallet is catching up to the selected chain":
                    return False
                raise
            return reply.get("error_code") != "wallet_balance_not_current"
        reply = {}
        node.wait(ready, f"{name} wallet catch-up", seconds=30)
        assert "error" not in reply, reply.get("error_code")
        assert reply["walletname"] == name
        return reply

    try:
        node.start()
        node.wallet = "Sender"
        receiver = create("Receiver")
        sender = create("Sender")
        node.generate(101, sender)
        node.migrate_storage()
        # Full-archive multi-wallet recovery uses a separate owner per
        # wallet. The legacy v2 fixture has a single index receipt.
        node.stop()
        subprocess.run([sys.argv[3], "--fixture-upgrade-wallet-index-v3",
                        str(node.datadir / "blockchain" / "utxo")],
                       check=True, timeout=45)
        node.start()
        node.generate(2, sender)
        select("Sender")
        before = balance("Sender")
        assert before["pending_public_count"] == before["pending_public_delta_una"] == 0
        assert before["immature"] > 0
        node.rpc("wallet.sendtoaddress", [receiver, 1.25])
        assert len(node.rpc("getrawmempool")) == 1
        outgoing = balance("Sender")
        assert outgoing["pending_public_count"] == 1
        assert -200_000_000 < outgoing["pending_public_delta_una"] < -125_000_000
        assert outgoing["confirmed"] == before["confirmed"]
        assert outgoing["immature"] == before["immature"]
        plain = node.rpc("wallet.getbalance")
        assert "pending_public_count" not in plain and "pending_public_delta_una" not in plain
        for field in ("confirmed", "spendable", "total", "unconfirmed", "immature"):
            assert plain[field] == outgoing[field]
        print("PASS sender net includes change and fee, confirmed and spendable unchanged by request", flush=True)

        select("Receiver")
        incoming = balance("Receiver")
        assert incoming["pending_public_count"] == 1
        assert incoming["pending_public_delta_una"] == 125_000_000
        assert incoming["pending_public_delta_una"] == node.rpc("getaddressbalance", [receiver])["unconfirmed"]
        assert incoming["confirmed"] == incoming["spendable"] == incoming["immature"] == 0
        print("PASS recipient sees 1.25 DIN pending and no spendable balance", flush=True)

        node.generate(1, sender)
        node.wait(lambda: balance("Receiver")["confirmed"] == 1.25, "receiver confirmation")
        confirmed = balance("Receiver")
        assert confirmed["pending_public_count"] == confirmed["pending_public_delta_una"] == 0
        select("Sender")
        settled = balance("Sender")
        assert settled["pending_public_count"] == settled["pending_public_delta_una"] == 0
        # One older 100 DIN reward matures at this height. The difference
        # must match the exact pending debit, including the fee.
        assert round((settled["confirmed"] - before["confirmed"] - 100) * 1e8) == outgoing["pending_public_delta_una"]
        print("PASS both wallet pending readings clear on confirmation", flush=True)
    finally:
        if node.process is not None and node.process.poll() is None:
            node.stop()
        shutil.rmtree(node.root)


if __name__ == "__main__":
    main()
