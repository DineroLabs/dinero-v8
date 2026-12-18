#!/usr/bin/env python3
"""Offline test of Qt's real folder selection and Core wallet adoption.

Arguments are dinerod, test_legacy_snapshot_fixture and test_wallet_startup.
All input databases are synthetic. No node or network is started.
"""
import hashlib
import json
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile
from contextlib import closing

daemon, fixture, desktop = [str(Path(x).resolve()) for x in sys.argv[1:]]
marker = "wallet_recovery_target_v1"


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def run(*cmd):
    child = subprocess.run(cmd, text=True, encoding="utf-8", errors="replace",
                           capture_output=True, timeout=90)
    check(child.returncode == 0, child.stdout[-1800:] + child.stderr[-1800:])
    return child.stdout


def wallet(folder, name, row, encrypted=False):
    (folder / "wallets").mkdir(parents=True, exist_ok=True)
    db = folder / "wallets" / f"wallet_{name}.db"
    with closing(sqlite3.connect(folder / "wallet_registry.db")) as reg:
        reg.execute("CREATE TABLE IF NOT EXISTS wallets(id INTEGER PRIMARY KEY, name TEXT UNIQUE, "
                    "path TEXT UNIQUE, encrypted INTEGER NOT NULL)")
        reg.execute("INSERT INTO wallets VALUES(?,?,?,?)", (row, name, str(db), int(encrypted)))
        reg.commit()
    with closing(sqlite3.connect(db)) as file:
        file.execute("CREATE TABLE encryption_metadata(id INTEGER PRIMARY KEY, encrypted INTEGER)")
        file.execute("INSERT INTO encryption_metadata VALUES(1,?)", (int(encrypted),))
        file.execute("CREATE TABLE synthetic_record(id INTEGER PRIMARY KEY, wallet TEXT)")
        file.execute("INSERT INTO synthetic_record VALUES(?,?)", (row, name))
        file.commit()


def files(folder):
    # The daemon can take a lock and read chain databases, but the original
    # wallet databases, journals and seed directory must survive unchanged.
    return {str(p.relative_to(folder)): hashlib.sha256(p.read_bytes()).hexdigest()
            for p in folder.rglob("*") if p.is_file() and
            p.relative_to(folder).parts[0].startswith(("wallet", "hd_wallet"))}


def select(root, mode="default"):
    return json.loads(run(desktop, "--fixture", daemon, str(root), mode))


def shielded_file(folder, version=0, populated=True):
    path = folder / "blockchain" / "shielded_nullifiers.db"
    with closing(sqlite3.connect(path)) as db:
        db.execute("CREATE TABLE nullifiers(nullifier BLOB PRIMARY KEY NOT NULL, block_height INTEGER NOT NULL)")
        if populated:
            db.executemany("INSERT INTO nullifiers VALUES (?, ?)",
                           [(bytes([i]) * 32, height) for i, height in enumerate((10088, 10100, 10158))])
        db.execute(f"PRAGMA user_version={version}")
        db.commit()
    return path


def shielded_controls(root):
    for case in ("stamped", "empty", "uninitialized", "legacy_layout", "no_wallet", "sidecar"):
        folder = root / case
        folder.mkdir(parents=True)
        (folder / "fixture-only").touch()
        old = folder / "Dinero"
        run(fixture, str(old), *([] if case == "legacy_layout" else ["ready"]))
        if case != "no_wallet":
            wallet(old, "Oscar", 19, True)
        cache = shielded_file(old, version=int(case == "stamped"), populated=case != "empty")
        if case == "uninitialized":
            cache.write_bytes(b"")
        if case == "sidecar":
            Path(str(cache) + "-wal").write_bytes(b"do not ignore a journal")
        before = cache.read_bytes(), files(old)
        result = select(folder)
        check(not result["problem"] and result["writes"] == 0 and
              Path(result["directory"]) == old and not result["active"], (case, result))
        check(before == (cache.read_bytes(), files(old)), (case, "changed original"))
        if case == "sidecar":
            check(Path(str(cache) + "-wal").read_bytes() == b"do not ignore a journal", "changed journal")
        print("PASS shielded no automatic copy", case, flush=True)


def scenario(root, mode):
    root.mkdir()
    (root / "fixture-only").touch()
    old = root / "Dinero"
    current = root / "Dinero-current-1"
    rebuild = mode == "unstamped_ready"
    run(fixture, str(old), "ready" if rebuild else "148375")
    wallet(old, "Oscar", 19, True)
    wallet(old, "Other wallet", 24)
    (old / "hd_wallet").mkdir()
    (old / "hd_wallet" / "fixture").write_bytes(b"synthetic store")
    if rebuild:
        cache = shielded_file(old)
        original_db = cache.read_bytes()
        status = run(daemon, "--legacy-snapshot-status", "--datadir", str(old))
        check("legacy_snapshot_status=shielded_history_rebuild" in status, status)
    action = "default"
    if mode == "orphan":
        with closing(sqlite3.connect(old / "wallet_registry.db")) as reg:
            reg.execute("DELETE FROM wallets WHERE name='Oscar'")
            reg.commit()
    if mode == "missing":
        (old / "wallets" / "wallet_Oscar.db").unlink()
    if mode in ("empty", "both"):
        action = "newer"
        current.mkdir()
        if mode == "both":
            # Deliberately collide on both wallet name and row id. Neither
            # database may be merged or become the other's backing file.
            wallet(current, "Oscar", 19)
        else:
            with closing(sqlite3.connect(current / "wallet_registry.db")) as reg:
                reg.execute("CREATE TABLE wallets(id INTEGER PRIMARY KEY, name TEXT, path TEXT, encrypted INTEGER)")
                reg.commit()
    if mode in ("interrupted", "completed"):
        action = "resume"
        target = root / "unfinished"
        if mode == "interrupted":
            target.mkdir()
            (target / marker).write_text(f"wallet_recovery_target_version=1\nstate=unfinished\nsource={old}\n",
                                         encoding="utf-8")
        else:
            run(daemon, "--adopt-wallets", "--from", str(old), "--datadir", str(target))
    before = files(old), files(current)
    first = select(root, action)
    check(before == (files(old), files(current)), (mode, "input wallets changed"))
    if mode in ("orphan", "missing"):
        expected = "source_unregistered_wallet_file" if mode == "orphan" else "source_wallet_file_missing"
        check(first["problem"] == expected and not first["directory"] and not first["active"]
              and first["writes"] == 0, (mode, first))
        return
    check(not first["problem"] and first["earlier"] and not first["pending"], (mode, first))
    recovered = Path(first["earlier"])
    if rebuild:
        check(original_db == cache.read_bytes(), "original shielded file changed")
        check(not (recovered / "blockchain").exists(), "copied unverified chain state")
        check(not list(cache.parent.glob(cache.name + "-*")), "created a SQLite sidecar")
    check(recovered not in {old, current} and "state=complete" in (recovered / marker).read_text(),
          (mode, first))
    check(Path(first["directory"]) == (current if mode == "both" else recovered), (mode, first))
    check(first["writes"] == int(mode != "completed"), (mode, first))
    if action == "resume":
        check(recovered == target, "resume abandoned a previous copy")
    with closing(sqlite3.connect(recovered / "wallet_registry.db")) as reg:
        rows = reg.execute("SELECT id, name, path, encrypted FROM wallets ORDER BY id").fetchall()
    check([(i, name, locked) for i, name, _, locked in rows] ==
          [(19, "Oscar", 1), (24, "Other wallet", 0)], (mode, rows))
    for row, name, path, _ in rows:
        check(Path(path) == recovered / "wallets" / f"wallet_{name}.db", "stale wallet path")
        with closing(sqlite3.connect(path)) as db:
            check(db.execute("SELECT * FROM synthetic_record").fetchall() == [(row, name)], "bad copy")
    check((recovered / "hd_wallet" / "fixture").read_bytes() == b"synthetic store", "missing HD store")
    again = select(root)
    check(again["directory"] == first["directory"] and again["writes"] == 0, (mode, again))
    if mode == "both":
        earlier = select(root, "older")
        check(Path(earlier["directory"]) == recovered and earlier["writes"] == 0, earlier)
    if mode == "plain":
        (recovered / marker).unlink()
        refused = select(root)
        check(not refused["directory"] and refused["writes"] == 0, "lost recovery marker")
    check(before == (files(old), files(current)), (mode, "input wallet changed after restart"))


def no_copy(root, *, legacy):
    root.mkdir()
    (root / "fixture-only").touch()
    old = root / "Dinero"
    run(fixture, str(old), *(["99677"] if legacy else []))
    if not legacy:
        wallet(old, "Oscar", 19, True)
    before = files(old)
    index = old / "blockchain" / "utxo"
    digest = hashlib.sha256(index.read_bytes()).digest()
    first = select(root)
    check(first["directory"] and not first["problem"] and first["writes"] == 0, first)
    target = Path(first["directory"])
    if legacy:
        check(list(root.glob("Dinero-current-*")) == [target] and Path(first["active"]) == target, first)
    else:
        check(target == old and not first["active"], first)
    again = select(root)
    check(again == first and not list(root.glob("Dinero-recovered-*")), again)
    check(files(old) == before and hashlib.sha256(index.read_bytes()).digest() == digest,
          "changed source during folder selection")
    print("PASS empty legacy folder" if legacy else "PASS existing full-history wallet", flush=True)


def registry_probe(root):
    # Model a stopped installation with a committed registry row in a WAL
    # but no shared-memory file. The discovery probe must not create one.
    old = root / "Dinero"
    old.mkdir(parents=True)
    (root / "fixture-only").touch()
    with closing(sqlite3.connect(root / "template.db")) as reg:
        reg.execute("PRAGMA journal_mode=WAL")
        reg.execute("CREATE TABLE wallets(id INTEGER PRIMARY KEY, name TEXT, path TEXT, encrypted INTEGER)")
        reg.commit()
        reg.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        reg.execute("INSERT INTO wallets VALUES(19,'Oscar','wallets/wallet_Oscar.db',1)")
        reg.commit()
        for suffix in ("", "-wal"):
            shutil.copyfile(root / ("template.db" + suffix), old / ("wallet_registry.db" + suffix))
    before = files(old)
    status = run(daemon, "--legacy-snapshot-status", "--datadir", str(old))
    check("wallet_material=present" in status and "legacy_snapshot_status=missing" in status, status)
    check(before == files(old), "probing registry changed the original journal family")
    print("PASS registry WAL", flush=True)


def unsupported(root):
    for unsupported_file in ("wallet.conf", "mediator_key.dat", "pool/pool_accounting.sqlite", "swaps/open"):
        old = root / unsupported_file.replace("/", "-") / "Dinero"
        old.mkdir(parents=True)
        (old.parent / "fixture-only").touch()
        material = old / unsupported_file
        material.parent.mkdir(exist_ok=True)
        material.write_bytes(b"fixture")
        first = select(old.parent)
        check(first["problem"] and not first["directory"] and not first["active"] and
              first["writes"] == 0 and material.read_bytes() == b"fixture", (unsupported_file, first))
    print("PASS older seed, mediator, pool and swap files", flush=True)


with tempfile.TemporaryDirectory(prefix="Dinero desktop upgrade ") as tmp:
    no_copy(Path(tmp) / "full-history", legacy=False)
    no_copy(Path(tmp) / "legacy-empty", legacy=True)
    registry_probe(Path(tmp) / "wal")
    unsupported(Path(tmp) / "unknown")
    shielded_controls(Path(tmp) / "shielded")
    # The regular production preflight reserves 32 GiB plus space for copies.
    if shutil.disk_usage(tmp).free < (32 << 30) + (8 << 20):
        print("SKIP insufficient free space for the full-history preflight")
        sys.exit(77)
    for case in ("plain", "empty", "both", "interrupted", "completed", "orphan", "missing", "unstamped_ready"):
        scenario(Path(tmp) / case, case)
        print("PASS", case, flush=True)
