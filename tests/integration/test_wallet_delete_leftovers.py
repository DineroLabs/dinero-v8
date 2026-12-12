#!/usr/bin/env python3
"""A new wallet never inherits the stores of a deleted wallet with its name.

Deleting a wallet removed wallets/wallet_<name>.db but left its post-quantum
key store (v7_p2mr_<name>.sqlite) and shielded note store
(shielded_notes_<name>.sqlite) behind, and the node also kept the shielded
note store open. A new wallet created later under the same name picked both
up: the old wallet's post-quantum keys and shielded notes showed up in it.

Plain regtest dinerod, offline. Checks:
  1. wallet.delete moves the wallet's p2mr and shielded note stores out of
     the way (kept under wallets/leftover/, since notes of the legacy key
     scheme cannot be rebuilt from the recovery phrase).
  2. Without a restart, a new wallet under the deleted wallet's name gets a
     p2mr store without the old wallet's keys and a shielded note store of
     its own.
  3. Stores an older version left behind under a name (no registry row, no
     wallet database) are moved to wallets/leftover/ when a wallet is
     created under that name, not taken over; the new wallet's stores are
     fresh.
  4. wallet.delete refuses a wallet whose note store holds an unspent note,
     and changes nothing.

Usage: test_wallet_delete_leftovers.py DINEROD
"""
import sqlite3
import sys
import tempfile
from pathlib import Path

from test_wallet_name_letters import Node, expect


def files(node):
    return sorted(p.name for p in (node.datadir / "wallets").iterdir() if p.is_file())


def p2mr_addresses(path):
    if not path.exists():
        return set()
    db = sqlite3.connect(f"file:{path}?mode=ro", uri=True)
    try:
        tables = {r[0] for r in db.execute("SELECT name FROM sqlite_master WHERE type='table'")}
        found = set()
        for table in tables:
            cols = [r[1] for r in db.execute(f"PRAGMA table_info('{table}')")]
            if "address" in cols:
                found |= {r[0] for r in db.execute(f"SELECT address FROM '{table}'")}
        return found
    finally:
        db.close()


def create(node, name):
    reply = node.call("wallet.createhd", {"name": name, "word_count": 12})
    expect(isinstance(reply, dict) and reply.get("success") is not False and not reply.get("error"),
           f"createhd {name} failed")
    return reply.get("first_p2mr_address")


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    dinerod = str(Path(sys.argv[1]).resolve(strict=True))
    base = Path(tempfile.mkdtemp(prefix="dinero-wallet-delete-"))
    node = Node(dinerod, base / "node")
    node.datadir.mkdir()
    wallets = node.datadir / "wallets"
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
        create(node, "Other")

        def delete_then_reuse_name():
            create(node, "Gone")
            node.call("wallet.open", {"name": "Gone"})
            node.call("wallet.listshielded")  # the node now holds Gone's note store open
            old_keys = p2mr_addresses(wallets / "v7_p2mr_Gone.sqlite")
            expect(old_keys, f"setup: no p2mr keys stored for Gone: {ascii(files(node))}")
            expect("shielded_notes_Gone.sqlite" in files(node), f"setup: no note store: {ascii(files(node))}")
            node.call("wallet.open", {"name": "Other"})
            node.call("wallet.delete", ["Gone"])
            left = [f for f in files(node) if "_Gone." in f]
            expect(not left, f"files left after delete: {ascii(left)}")
            kept = list((wallets / "leftover").rglob("v7_p2mr_Gone.sqlite"))
            expect(len(kept) == 1, f"the deleted wallet's p2mr store was not kept: {ascii([str(p) for p in kept])}")

            create(node, "Gone")
            node.call("wallet.open", {"name": "Gone"})
            node.call("wallet.listshielded")
            node.call("wallet.open", {"name": "Other"})
            inherited = old_keys & p2mr_addresses(wallets / "v7_p2mr_Gone.sqlite")
            expect(not inherited, "the new wallet holds the deleted wallet's post-quantum keys")
            expect("shielded_notes_Gone.sqlite" in files(node),
                   "the new wallet has no shielded note store of its own (the old one was reused)")

        def older_leftovers_moved_aside():
            create(node, "Left")
            node.call("wallet.open", {"name": "Left"})
            node.call("wallet.listshielded")
            node.call("wallet.open", {"name": "Other"})
            old_keys = p2mr_addresses(wallets / "v7_p2mr_Left.sqlite")
            expect(old_keys, "setup: no p2mr keys stored for Left")
            node.stop()
            # What an older version's delete left: the registry row and the
            # wallet database are gone, the two stores are still there.
            registry = sqlite3.connect(node.datadir / "wallet_registry.db")
            with registry:
                registry.execute("DELETE FROM wallets WHERE name = 'Left'")
            registry.close()
            for suffix in ("", "-wal", "-shm"):
                (wallets / f"wallet_Left.db{suffix}").unlink(missing_ok=True)
            node.start()

            create(node, "Left")
            node.call("wallet.open", {"name": "Left"})
            node.call("wallet.listshielded")
            node.call("wallet.open", {"name": "Other"})
            inherited = old_keys & p2mr_addresses(wallets / "v7_p2mr_Left.sqlite")
            expect(not inherited, "the new wallet took over the leftover post-quantum keys")
            kept = [p for p in (wallets / "leftover").rglob("v7_p2mr_Left.sqlite")] if (wallets / "leftover").exists() else []
            expect(len(kept) == 1 and old_keys <= p2mr_addresses(kept[0]),
                   f"the leftover p2mr store was not kept in wallets/leftover: {ascii([str(p) for p in kept])}")

        def unspent_note_blocks_delete():
            create(node, "Notes")
            node.call("wallet.open", {"name": "Notes"})
            node.call("wallet.listshielded")
            node.call("wallet.open", {"name": "Other"})
            store = wallets / "shielded_notes_Notes.sqlite"
            db = sqlite3.connect(store)
            with db:
                db.execute(
                    "INSERT INTO shielded_notes (value_una, secret_key, nullifier_key, public_key, randomness, "
                    "commitment, confirmed, spent) VALUES (5000, x'01', x'02', x'03', x'04', x'05', 1, 0)")
            db.close()
            before = files(node)
            refused = False
            try:
                node.call("wallet.delete", ["Notes"])
            except RuntimeError:
                refused = True
            expect(refused, "deleting a wallet with an unspent shielded note was not refused")
            expect(files(node) == before and "Notes" in node.wallets(), "a refused delete changed something")

        case("delete removes the stores and a new wallet under the name starts fresh", delete_then_reuse_name)
        case("delete is refused while the note store holds an unspent note", unspent_note_blocks_delete)
        case("leftover stores from an older version are moved aside, not taken over", older_leftovers_moved_aside)
    finally:
        node.stop()

    if failures:
        print(f"FAILED: {failures} of 3 wallet delete checks", flush=True)
        return 1
    print("ALL 3 WALLET DELETE CHECKS PASSED", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
