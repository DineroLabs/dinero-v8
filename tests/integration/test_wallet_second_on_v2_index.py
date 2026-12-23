#!/usr/bin/env python3
"""A second wallet on the older (v2) full-node wallet index.

The v2 index keeps one delivery receipt for the whole data folder. After
Orchard activation only the wallet that owns it receives blocks. Any other
wallet must be told to update the index; it must never be shown the total it
had before it was left behind. After the offline update each wallet has its
own receipt and the total is right. Disposable regtest wallets only.
"""
import shutil
import subprocess
import sys

from test_orchard_daemon_wallet_cycle import Node, RpcError

UPGRADE_CODE = "wallet_index_upgrade_required"
UPGRADE_TEXT = "Wallet index upgrade required"


def main():
    if not __debug__:
        raise RuntimeError("This regtest requires Python assertions")
    node = Node(sys.argv[1], sys.argv[2])

    def create(name):
        created = node.rpc("wallet.createhd", [name, 12, "", node.password])
        assert created["success"]
        created.clear()
        node.rpc("wallet.unlock", [node.password, 3600])
        return node.rpc("wallet.getnewaddress", ["taproot", "second"])["address"]

    def select(name):
        node.rpc("wallet.open", {"name": name})
        return node.rpc("wallet.unlock", [node.password, 3600])

    def read(method):
        """Return (reply, refusal code or text). Both transports are accepted."""
        try:
            reply = node.raw(method)
        except RpcError as exc:
            return None, exc.rpc_message or ""
        if isinstance(reply, dict) and "error" in reply:
            return reply, reply.get("error_code") or reply["error"]
        return reply, None

    def balance(name, seconds=60):
        reply = {}

        def ready():
            nonlocal reply
            reply, refusal = read("wallet.getbalance")
            if refusal is None:
                return True
            assert refusal in ("wallet_balance_not_current", "wallet_unlock_required",
                               "Legacy transparent wallet is catching up to the selected chain"), refusal
            return False
        node.wait(ready, f"{name} wallet catch-up", seconds=seconds)
        assert reply["walletname"] == name
        return reply

    try:
        node.start()
        node.wallet = "Sender"
        receiver = create("Receiver")
        sender = create("Sender")
        node.generate(101, sender)
        node.migrate_storage()
        # Sender is selected while the chain crosses activation, so the one
        # v2 receipt is sealed for Sender.
        node.generate(2, sender)
        select("Sender")
        funded = balance("Sender")
        assert funded["confirmed"] > 100
        node.rpc("wallet.sendtoaddress", [receiver, 1.25])
        node.generate(1, sender)
        node.wait(lambda: balance("Sender")["confirmed"] != funded["confirmed"], "sender settlement")
        settled = balance("Sender")
        assert node.rpc("getaddressbalance", [receiver])["confirmed"] == 125_000_000

        unlocked = select("Receiver")
        assert unlocked.get("recovery_mode") == "upgrade_required", unlocked.get("recovery_mode")
        for method in ("wallet.getbalance", "wallet.getwalletinfo", "wallet.listunspent"):
            reply, refusal = read(method)
            assert refusal is not None and (refusal == UPGRADE_CODE or refusal.startswith(UPGRADE_TEXT)), \
                f"{method} answered for a wallet the v2 index cannot serve: {refusal}"
            if isinstance(reply, dict):
                assert reply.get("retryable") is False
                for amount in ("confirmed", "spendable", "total", "balance"):
                    assert amount not in reply, f"{method} leaked {amount}"
        print("PASS second wallet on the v2 index is refused with the update instruction", flush=True)

        select("Sender")
        assert balance("Sender")["confirmed"] == settled["confirmed"]
        print("PASS the wallet that owns the v2 receipt is still served", flush=True)

        node.stop()
        subprocess.run([sys.argv[3], "--fixture-upgrade-wallet-index-v3",
                        str(node.datadir / "blockchain" / "utxo")],
                       check=True, timeout=45)
        node.start()
        select("Receiver")
        node.wait(lambda: balance("Receiver")["confirmed"] == 1.25, "receiver total after the update")
        select("Sender")
        assert balance("Sender")["confirmed"] == settled["confirmed"]
        print("PASS after the offline update the second wallet shows its confirmed 1.25 DIN", flush=True)
    finally:
        if node.process is not None and node.process.poll() is None:
            node.stop()
        shutil.rmtree(node.root)


if __name__ == "__main__":
    main()
