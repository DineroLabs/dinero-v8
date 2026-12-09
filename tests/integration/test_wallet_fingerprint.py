#!/usr/bin/env python3
"""Every wallet in the list carries its fingerprint, the same on every device.

The BIP32 master fingerprint comes from the recovery phrase, so it identifies
a wallet across computers and phones where wallet names are only local
labels. Before this check the node returned it only when creating a wallet;
the wallet list had names alone, a restore reported the first 12 characters
of the first address as its "fingerprint", and creation and wallet.getinfo
disagreed on letter case.

Plain regtest dinerod, offline. Checks:
  1. wallet.listwallets gives each wallet its fingerprint: 8 lowercase hex
     characters, equal to what wallet.createhd returned.
  2. Restoring the same phrase under another name reports the same
     fingerprint, and the list shows it for the restored wallet too.
  3. wallet.getinfo reports the same fingerprint as the list.
  4. A wallet listed without a fingerprint (an older registry) gets it back
     once it is opened and its info read.

The phrase is never printed. Usage: test_wallet_fingerprint.py DINEROD
"""
import re
import sqlite3
import sys
import tempfile
from pathlib import Path

from test_wallet_name_letters import Node, expect

HEX8 = re.compile(r"^[0-9a-f]{8}$")


def listed(node):
    out = {}
    for w in node.call("wallet.listwallets"):
        if isinstance(w, dict):
            out[w.get("name")] = w.get("fingerprint")
    return out


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    dinerod = str(Path(sys.argv[1]).resolve(strict=True))
    base = Path(tempfile.mkdtemp(prefix="dinero-wallet-fingerprint-"))
    node = Node(dinerod, base / "node")
    node.datadir.mkdir()
    failures = 0

    def case(label, run):
        nonlocal failures
        try:
            run()
            print(f"PASS {label}", flush=True)
        except Exception as e:
            failures += 1
            print(f"FAIL {label}: {ascii(str(e))[:300]}", flush=True)

    state = {}
    try:
        node.start()

        def created_wallet_is_listed_with_its_fingerprint():
            reply = node.call("wallet.createhd", {"name": "Main", "word_count": 12})
            state["phrase"] = reply.get("mnemonic") or ""
            state["fp"] = reply.get("fingerprint")
            expect(HEX8.match(state["fp"] or ""), f"createhd fingerprint is {ascii(state['fp'])}")
            fps = listed(node)
            expect(fps.get("Main") == state["fp"], f"listed fingerprint is {ascii(fps.get('Main'))}")

        def restored_wallet_has_the_same_fingerprint():
            reply = node.call("wallet.restore", {"name": "Phone copy", "mnemonic": state.pop("phrase", "")})
            expect(reply.get("fingerprint") == state["fp"],
                   f"restore reported {ascii(reply.get('fingerprint'))}, expected {state['fp']}")
            fps = listed(node)
            expect(fps.get("Phone copy") == state["fp"], f"listed fingerprint is {ascii(fps.get('Phone copy'))}")

        def getinfo_agrees():
            node.call("wallet.open", {"name": "Main"})
            info = node.call("wallet.getinfo")
            expect(info.get("fingerprint") == state["fp"], f"getinfo fingerprint is {ascii(info.get('fingerprint'))}")

        def missing_fingerprint_comes_back():
            node.call("wallet.open", {"name": "Phone copy"})
            node.stop()
            registry = sqlite3.connect(node.datadir / "wallet_registry.db")
            with registry:
                registry.execute("UPDATE wallets SET fingerprint = NULL WHERE name = 'Main'")
            registry.close()
            node.start()
            expect(not listed(node).get("Main"), "setup: the fingerprint was not cleared")
            node.call("wallet.open", {"name": "Main"})
            node.call("wallet.getinfo")
            expect(listed(node).get("Main") == state["fp"], f"listed fingerprint is {ascii(listed(node).get('Main'))}")

        case("a created wallet is listed with its fingerprint", created_wallet_is_listed_with_its_fingerprint)
        case("a restored copy has the same fingerprint", restored_wallet_has_the_same_fingerprint)
        case("wallet.getinfo agrees with the list", getinfo_agrees)
        case("a missing fingerprint comes back once the wallet is opened", missing_fingerprint_comes_back)
    finally:
        state.clear()
        node.stop()

    if failures:
        print(f"FAILED: {failures} of 4 wallet fingerprint checks", flush=True)
        return 1
    print("ALL 4 WALLET FINGERPRINT CHECKS PASSED", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
