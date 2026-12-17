#!/usr/bin/env python3
"""Offline desktop upgrade of funded v8.2.8 wallets. Disposable regtest data only.

Pass the release dinerod, candidate dinerod, test_wallet_startup,
test_orchard_wallet_cycle_daemon and test_legacy_snapshot_fixture binaries.
Only the stopped synthetic old folder contains a historical index marker.
All nodes use isolated regtest. The Orchard test entry point
supplies the activation schedule absent on ordinary regtest.
"""
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import secrets
import shutil
import subprocess
import sys
import tempfile
import time

from test_wallet_name_letters import Node, free_port, expect


@contextmanager
def offline(binary, folder, *, orchard=False, replay_source=False):
    # Only the blocks destined for the Orchard helper require its special
    # PoW schedule. The desktop's regular folder probe rejects that profile.
    profile = ["--regtest-enforce-pow", "--consensus-sixty-second-height=1"] if replay_source else []
    node = Node(binary, folder)
    folder.mkdir(exist_ok=True)
    with node.log.open("ab") as log:
        node.proc = subprocess.Popen(
            [binary, *profile,
             "--regtest", "--server", f"--datadir={folder}",
             f"--rpcport={node.rpcport}", f"--port={node.port}", f"--wallet-socket-port={free_port()}",
             "--listen=0", "--p2p.offline=1", "--portmap=0", "--lightning.oracles.enable=0",
             "--wallet.socket.enable=0", "--utreexo=1", "--utreexo-bridge=1"],
            stdin=subprocess.PIPE, stdout=log, stderr=subprocess.STDOUT,
            env={**os.environ, "DINERO_TEST_AUTOMATIC_STORAGE_UPGRADE": "1"})
    try:
        for _ in range(240):
            if node.proc.poll() is not None:
                raise RuntimeError("regtest process exited during setup")
            try:
                if isinstance(node.call("getblockcount"), int):
                    break
            except (OSError, RuntimeError, ValueError):
                pass
            time.sleep(0.5)
        else:
            raise RuntimeError("regtest timeout")
        expect(node.call("getblockchaininfo")["chain"] == "regtest", "wrong network")
        yield node
    finally:
        if node.proc.poll() is None:
            if orchard:
                try:
                    node.proc.communicate(b"stop\n", timeout=120)
                except subprocess.TimeoutExpired:
                    node.proc.kill()
                    node.proc.wait(timeout=30)
                    raise
            else:
                node.stop()
            expect(node.proc.returncode == 0, "regtest shutdown failed")


def confirmed(node, wallet):
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        try:
            b = node.call("wallet.getbalance")
            if b.get("walletname") == wallet and b.get("confirmed", 0) > 0:
                return b["confirmed"]
        except RuntimeError as exc:
            if "catching up" not in str(exc):
                raise
        time.sleep(0.5)
    raise RuntimeError("funded balance not confirmed")


def checksum(root):
    return {str(p.relative_to(root)): hashlib.sha256(p.read_bytes()).hexdigest()
            for p in root.rglob("*") if p.is_file() and p.relative_to(root).parts[0].startswith(("wallet", "hd_wallet"))}


def open_locked(node, password):
    opened = node.call("wallet.open", {"name": "Oscar"})
    expect(opened["encrypted"] and opened["locked"], "expected locked wallet")
    expect(node.call("wallet.unlock", [password, 600])["success"], "unlock failed")


def fund_pair(n, password):
    n.call("wallet.open", {"name": "default"})
    sink = n.address()
    for name in ("Another", "Oscar"):
        created = n.call("wallet.createhd", [name, 12, "", password if name == "Oscar" else ""])
        expect(created.get("wallet_name") == name, "could not create regtest wallet")
        created.clear()
    n.call("wallet.open", {"name": "Another"})
    other = n.address()
    open_locked(n, password)
    address = n.address()
    print("v8.2.8 created two disposable regtest wallets", flush=True)
    n.call("generatetoaddress", [1, address], timeout=300)
    n.call("generatetoaddress", [1, other], timeout=300)
    n.call("generatetoaddress", [99, sink], timeout=300)
    before = confirmed(n, "Oscar")
    n.call("wallet.open", {"name": "Another"})
    # v8.2.8 tracked only the selected wallet when these blocks were
    # mined. Establish the control balance on that old node only.
    n.call("wallet.rescanblockchain", [0], timeout=120)
    second = confirmed(n, "Another")
    open_locked(n, password)
    expect(before == second == 100 and address != other, "expected two distinct funded wallets")
    return sink, address, other, before, second


def prepare_full_history(root, previous, daemon, desktop):
    """Keep one funded ordinary folder through the same binary replacements."""
    root.mkdir()
    (root / "fixture-only").touch()
    data = root / "Dinero"
    password = secrets.token_urlsafe(24)
    with offline(previous, data) as n:
        _, address, other, before, second = fund_pair(n, password)
        names = n.wallets()
        expect(n.call("getblockcount") == 101, "ordinary source height")
        tip = n.call("getblockhash", [101])
    expected_files = checksum(data)
    expect(expected_files and not (data / "regtest-pow-profile").exists(), "expected ordinary funded regtest")

    def reopen(binary, phase, *, select=False):
        nonlocal expected_files
        expect(checksum(data) == expected_files, "installer changed full-history wallet files")
        if select:
            result = json.loads(subprocess.check_output(
                [desktop, "--fixture", daemon, root, "default"], timeout=90))
            expect(not result["problem"] and Path(result["directory"]) == data and result["writes"] == 0,
                   "full-history folder should be selected without a copy")
            expect(checksum(data) == expected_files, "wallet selection changed existing wallet files")
        with offline(binary, data) as n:
            expect(n.call("getblockcount") == 101 and n.call("getblockhash", [101]) == tip, "ordinary tip")
            expect(n.wallets() == names, "ordinary wallet list")
            open_locked(n, password)
            expect(address in n.addresses() and confirmed(n, "Oscar") == before, "ordinary locked wallet")
            n.call("wallet.open", {"name": "Another"})
            expect(other in n.addresses() and confirmed(n, "Another") == second, "ordinary second wallet")
        expected_files = checksum(data)
        print("PASS in-place", phase, "with unchanged tip, addresses and balances", before, second, flush=True)

    return reopen


def main(base, previous, daemon, desktop, cycle, fixture, *, upgrade=None, rollback=None):
    password = secrets.token_urlsafe(24)
    reopen = prepare_full_history(base / "ordinary", previous, daemon, desktop)
    old = base / "v828"
    restored = base / "Dinero"
    (base / "fixture-only").touch()
    with offline(previous, old, replay_source=True) as n:
        sink, address, other, before, second = fund_pair(n, password)
        height = n.call("getblockcount")
        expect(height == 101, "source height")
        tip = n.call("getblockhash", [height])
        print("source", height, "blocks, confirmed regtest DIN", before, second, flush=True)
        blocks = []
        for i in range(1, height + 1):
            blocks.append(n.call("getblock", [n.call("getblockhash", [i]), 0]))
            time.sleep(0.09)
        names = n.wallets()
    restored.mkdir()
    for part in old.iterdir():
        if part.name.startswith(("wallet_registry.db", "hd_wallet", "wallets")):
            if part.is_dir():
                shutil.copytree(part, restored / part.name)
            else:
                shutil.copy2(part, restored / part.name)
    subprocess.run([fixture, str(restored), "148375"], check=True, timeout=60, stdout=subprocess.DEVNULL)
    initial = checksum(restored)
    original = checksum(old)
    # The Windows installation rehearsal replaces the binaries in place only
    # while both nodes are stopped. Standalone runs use separate binaries.
    if upgrade is not None:
        upgrade()
        expect(checksum(restored) == initial and checksum(old) == original, "installer changed the old wallet files")
    reopen(daemon, "v8.2.10", select=True)
    reopen(daemon, "v8.2.10 restart", select=True)
    bound = base / "bound-profile"
    bound.mkdir()
    subprocess.run([cycle, "--fixture-bind-profile-only", f"--datadir={bound}"], check=True, timeout=30)

    def launch():
        return json.loads(subprocess.check_output([desktop, "--fixture", daemon, str(base), "funded"], timeout=90))

    info = launch()
    expect(info["writes"] == 1 and info["directory"], "copy failed " + info["problem"])
    target = Path(info["directory"])
    print("Qt selected a new full-history copy", flush=True)
    with offline(cycle, target, orchard=True) as n:
        expect(n.wallets() == names, "wallet list changed")
        print("loaded wallets", sorted(names), flush=True)
        for block in blocks:
            n.call("submitblock", [block])
            time.sleep(0.08)
        expect(n.call("getblockcount") == height and n.call("getblockhash", [height]) == tip, "wrong replay tip")
        print("replayed same tip", flush=True)
        job = n.call("mining.getjob", {"address": sink})
        expect(job["height"] == 102, "unexpected activation height")
        header = bytearray.fromhex(job["header_hex"])
        offset, size = job["nonce_offset"], job["nonce_size"]
        expect(size == 4 and 0 <= offset <= len(header)-size, "invalid header")
        for nonce in range(1_000_000):
            header[offset:offset + size] = nonce.to_bytes(size, "little")
            digest = hashlib.sha256(hashlib.sha256(header).digest()).digest()
            if int.from_bytes(digest, "big") <= int(job["target"], 16):
                n.call("mining.submit", {"job_id": job["job_id"], "nonce": nonce})
                break
        else:
            raise RuntimeError("could not mine activation block")
        expect(n.call("getblockcount") == 102 and n.call("getbestblockhash") == digest.hex(), "activation failed")
        print("activated Orchard on isolated chain", flush=True)
        open_locked(n, password)
        expect(confirmed(n, "Oscar") == before, "wrong recovered balance")
        view = n.call("wallet.getbalance")
        if view.get("whole_wallet_ready") is False:
            expect(view.get("wallet_scope") == "legacy_transparent_only" and
                   view.get("balance_scope") == "transparent_current_tip" and
                   isinstance(view.get("send_ready"), bool) and
                   (not view["send_ready"] or view.get("send_scope") == "transparent_recovered_v3"),
                   "incomplete or unknown balance scope")
        expect(address in n.addresses(), "address missing")
        health = n.call("blockchain.getsynchealth")
        print("same address and confirmed balance after replay", flush=True)
        expect(health["initialblockdownload"] is False and health["block_download"]["is_fully_synchronized"],
               "node still syncing")
        n.call("wallet.open", {"name": "Another"})
        expect(confirmed(n, "Another") == second and other in n.addresses(), "second wallet mismatch")
        print("verified second funded wallet", flush=True)
    again = launch()
    expect(Path(again["directory"]) == target and again["writes"] == 0, "duplicate recovery")
    with offline(cycle, target, orchard=True) as n:
        open_locked(n, password)
        expect(confirmed(n, "Oscar") == before and address in n.addresses(), "wrong wallet on restart")
        n.call("wallet.open", {"name": "Another"})
        expect(confirmed(n, "Another") == second and other in n.addresses(), "second wallet restart")
    expect(checksum(restored) == initial and checksum(old) == original, "source wallets modified")
    if rollback is not None:
        rollback()
        expect(checksum(restored) == initial and checksum(old) == original, "rollback changed the old wallet files")
    with offline(previous, old, replay_source=True) as n:
        open_locked(n, password)
        expect(n.wallets() == names, "wallet list changed on rollback")
        expect(confirmed(n, "Oscar") == before and address in n.addresses(), "source reopen failed")
        n.call("wallet.open", {"name": "Another"})
        expect(confirmed(n, "Another") == second and other in n.addresses(), "second source reopen failed")
    reopen(previous, "v8.2.8 rollback")
    print("PASS funded replay, restart, source hashes and original v8.2.8 reopen", flush=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="dinero-funded-upgrade-") as tmp:
        main(Path(tmp), *(str(Path(a).resolve(strict=True)) for a in sys.argv[1:]))
