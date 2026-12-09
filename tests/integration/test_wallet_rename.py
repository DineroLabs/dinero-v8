#!/usr/bin/env python3
"""wallet.rename renames a wallet for good: its row, its files, its name.

wallet.rename used to run its UPDATE against the open wallet's own database
instead of the wallet registry, so it failed ("no such table: wallets") or
changed nothing, and it never moved the wallet's files. A user whose wallet
an older version stored as "tednja" (its letters dropped from "Štednja") had
no way to give it its name back.

Plain regtest dinerod, offline. Checks:
  1. A wallet that is not open is renamed to a non-English name: the reply
     gives the stored name, the wallet list and the files on disk change, the
     registry row keeps its id, and after a restart the wallet opens under the
     new name with its address and its p2mr store.
  2. A name with punctuation is stored and returned in its clean form.
  3. Renaming the open wallet is refused and changes nothing.
  4. Renaming onto an existing wallet's name is refused and changes nothing.
  5. A leftover file under the new name makes the rename refuse and change
     nothing (the file would otherwise be taken over by the renamed wallet).
  6. Without a restart, a new wallet under the old name gets stores of its
     own; the renamed wallet's shielded note store (which the node had open)
     is not touched.
  7. Without a restart, a renamed wallet opens under its new name and no
     file reappears under the old one.

Usage: test_wallet_rename.py DINEROD
"""
import sqlite3
import sys
import tempfile
from pathlib import Path

from test_wallet_name_letters import Node, expect


def files(node):
    return sorted(p.name for p in (node.datadir / "wallets").iterdir())


def registry_rows(node):
    db = sqlite3.connect(f"file:{node.datadir / 'wallet_registry.db'}?mode=ro", uri=True)
    try:
        return {name: (row_id, path) for row_id, name, path in db.execute("SELECT id, name, path FROM wallets")}
    finally:
        db.close()


def rename(node, old, new):
    return node.call("wallet.rename", [old, new])


def refused(node, old, new):
    """The node reports a refused rename as an RPC error."""
    try:
        reply = node.call("wallet.rename", [old, new])
    except RuntimeError:
        return True
    return isinstance(reply, dict) and bool(reply.get("error")) and not reply.get("success")


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    dinerod = str(Path(sys.argv[1]).resolve(strict=True))
    base = Path(tempfile.mkdtemp(prefix="dinero-wallet-rename-"))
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
            print(f"FAIL {label}: {ascii(str(e))}", flush=True)

    try:
        node.start()
        node.call("wallet.createhd", {"name": "tednja", "word_count": 12})
        node.call("wallet.open", {"name": "tednja"})
        address = node.address()
        node.call("wallet.listshielded")  # opens tednja's shielded note store in the node
        node.call("wallet.createhd", {"name": "Other", "word_count": 12})
        node.call("wallet.open", {"name": "Other"})
        expect("v7_p2mr_tednja.sqlite" in files(node), f"setup: no p2mr store for tednja: {ascii(files(node))}")

        def renamed_for_good():
            row_id = registry_rows(node)["tednja"][0]
            reply = rename(node, "tednja", "Štednja 貯金")
            expect(isinstance(reply, dict) and reply.get("success") and reply.get("name") == "Štednja 貯金",
                   f"rename reply: {ascii(str(reply))}")
            rows = registry_rows(node)
            expect("tednja" not in rows and rows.get("Štednja 貯金", (None,))[0] == row_id,
                   f"registry rows: {ascii(str(rows))}")
            expect(Path(rows["Štednja 貯金"][1]).name == "wallet_Štednja 貯金.db",
                   f"registry path: {ascii(rows['Štednja 貯金'][1])}")
            on_disk = files(node)
            expect("wallet_Štednja 貯金.db" in on_disk and "v7_p2mr_Štednja 貯金.sqlite" in on_disk
                   and not any("tednja" in f and "Štednja" not in f for f in on_disk),
                   f"files after rename: {ascii(on_disk)}")
            node.stop()
            node.start()
            expect(node.wallets() >= {"Štednja 貯金", "Other"} and "tednja" not in node.wallets(),
                   f"wallets after restart: {ascii(sorted(node.wallets()))}")
            node.call("wallet.open", {"name": "Štednja 貯金"})
            expect(address in node.addresses(), "the renamed wallet does not have its address")
            expect(not any(f.startswith(("v7_p2mr_tednja", "shielded_notes_tednja")) for f in files(node)),
                   f"opening the renamed wallet left stores under the old name: {ascii(files(node))}")
            node.call("wallet.open", {"name": "Other"})

        def punctuation_cleaned():
            node.call("wallet.createhd", {"name": "Spare", "word_count": 12})
            node.call("wallet.open", {"name": "Other"})
            reply = rename(node, "Spare", "My  Spare!")
            expect(isinstance(reply, dict) and reply.get("name") == "My Spare", f"rename reply: {ascii(str(reply))}")
            expect("My Spare" in node.wallets() and "My  Spare!" not in node.wallets(),
                   f"wallets: {ascii(sorted(node.wallets()))}")

        def open_wallet_refused():
            before = (registry_rows(node), files(node))
            expect(refused(node, "Other", "Renamed"), "renaming the open wallet was not refused")
            expect((registry_rows(node), files(node)) == before, "a refused rename changed something")

        def existing_name_refused():
            before = (registry_rows(node), files(node))
            expect(refused(node, "My Spare", "Štednja 貯金"), "renaming onto an existing name was not refused")
            expect((registry_rows(node), files(node)) == before, "a refused rename changed something")

        def leftover_file_refused():
            (node.datadir / "wallets" / "shielded_notes_Fresh.sqlite").write_bytes(b"")
            before = (registry_rows(node), files(node))
            expect(refused(node, "My Spare", "Fresh"), "a leftover file under the new name was not refused")
            expect((registry_rows(node), files(node)) == before, "a refused rename changed something")

        def reused_old_name_gets_fresh_stores():
            # No restart in between: the node still has the renamed wallet's
            # shielded note store open from its last use. A new wallet under
            # the old name must get its own store, never that one.
            node.call("wallet.createhd", {"name": "Temp", "word_count": 12})
            node.call("wallet.open", {"name": "Temp"})
            node.call("wallet.listshielded")
            node.call("wallet.open", {"name": "Other"})
            expect("shielded_notes_Temp.sqlite" in files(node), f"setup: no store for Temp: {ascii(files(node))}")
            reply = rename(node, "Temp", "Темп")
            expect(isinstance(reply, dict) and reply.get("name") == "Темп", f"rename reply: {ascii(str(reply))}")
            node.call("wallet.createhd", {"name": "Temp", "word_count": 12})
            node.call("wallet.open", {"name": "Temp"})
            node.call("wallet.listshielded")
            node.call("wallet.open", {"name": "Other"})
            # If the node had kept the renamed store under the old name, it
            # would have used that one and never created this file.
            expect("shielded_notes_Temp.sqlite" in files(node),
                   f"the new wallet has no shielded note store of its own: {ascii(files(node))}")

        def renamed_opens_without_restart():
            node.call("wallet.createhd", {"name": "Second", "word_count": 12})
            node.call("wallet.open", {"name": "Second"})
            second_address = node.address()
            node.call("wallet.listshielded")
            node.call("wallet.open", {"name": "Other"})
            reply = rename(node, "Second", "Друга")
            expect(isinstance(reply, dict) and reply.get("name") == "Друга", f"rename reply: {ascii(str(reply))}")
            node.call("wallet.open", {"name": "Друга"})
            expect(second_address in node.addresses(), "the renamed wallet does not have its address")
            node.call("wallet.open", {"name": "Other"})
            expect(not any("Second" in f for f in files(node)),
                   f"files came back under the old name: {ascii(files(node))}")

        case("a closed wallet is renamed for good", renamed_for_good)
        case("a new wallet under the old name gets fresh stores", reused_old_name_gets_fresh_stores)
        case("a renamed wallet opens without a restart", renamed_opens_without_restart)
        case("punctuation is cleaned once", punctuation_cleaned)
        case("the open wallet is not renamed", open_wallet_refused)
        case("an existing name is not taken", existing_name_refused)
        case("a leftover file under the new name is not taken over", leftover_file_refused)
    finally:
        node.stop()

    if failures:
        print(f"FAILED: {failures} of 7 wallet rename checks", flush=True)
        return 1
    print("ALL 7 WALLET RENAME CHECKS PASSED", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
