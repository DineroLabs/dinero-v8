"""Move a funded regtest wallet through three binaries and restore a second wallet from seed."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

from exercise import MNEMONIC
from wallet_cleanup import clean_wallets
from stack import CORE, HERE, digest

sys.path.insert(0, str(CORE / "tests/integration"))
from test_orchard_daemon_wallet_cycle import RpcError
from test_orchard_multinode_cycle import Follower, Miner, follow, state

CATCHING_UP = "Legacy transparent wallet is catching up to the selected chain"
NO_JOB_YET = "Selected Orchard mining construction unavailable"

class WalletMiner(Miner):
    # The existing lifecycle helper retries a signed request after a cold
    # restart. Select accounts explicitly since the recovery wallet has only 0.
    def restart(self, reindex=False, accounts=None):
        super().restart(reindex, self.accounts if accounts is None else accounts)

    def solve(self, address):
        # The funding node may still be busy with the block before. Its answer
        # for that is the only one waited out.
        def job_ready():
            try:
                self.rpc("mining.getjob", {"address": address})
            except RpcError as refusal:
                if refusal.rpc_message != NO_JOB_YET:
                    raise
                return False
            return True
        self.wait(job_ready, "a mining job for the next block", seconds=60)
        return super().solve(address)

def restored_at_tip(wallet, expected_tip):
    # Unlock starts recovery. Let it finish before asking the same wallet to
    # replay account zero again. Do not turn a failed RPC into a retry.
    info = wallet.rpc("wallet.getwalletinfo", [])
    if info.get("walletname") != wallet.wallet:
        raise ValueError("unexpected wallet during account zero recovery")
    if "orchard_account0_recovery" in info:
        if info["orchard_account0_recovery"].get("state") != "in_progress":
            raise ValueError("restored wallet is not recovering after unlock")
        return False
    result = wallet.rpc("wallet.orchard.recoveraccount0", {})
    if (result["complete"] is not True or result["generated"] is not False
            or result["checkpoint_hash"] != expected_tip):
        raise ValueError("account zero was not recovered at the expected tip")
    return True

def upgrade_wallet_index(wallet):
    # The candidate serves one wallet from a folder's v2 wallet index and
    # refuses any other until the operator's offline upgrade. Run that upgrade
    # with the node stopped, then reopen the same wallet on the same tip.
    tip = wallet.rpc("getbestblockhash")
    wallet.stop()
    subprocess.run([wallet.binary, "--fixture-upgrade-wallet-index-v3", f"--datadir={wallet.datadir}"],
                   check=True, timeout=120)
    wallet.start()
    wallet.rpc("wallet.open", [wallet.wallet])
    unlocked = wallet.rpc("wallet.unlock", [wallet.password, 3600])
    if (unlocked["success"] is not True or unlocked.get("recovery_mode") == "upgrade_required"
            or wallet.rpc("getbestblockhash") != tip):
        raise ValueError("wallet index upgrade did not release the restored wallet at the same tip")
    wallet.refresh_wallet_binding()

    def caught_up():
        # The upgraded index rebuilds this wallet's history from the chain in
        # the background. Its catch-up answer is the only one waited out.
        try:
            wallet.rpc("wallet.getwalletinfo", [])
        except RpcError as refusal:
            if refusal.rpc_message != CATCHING_UP:
                raise
            return False
        return True
    wallet.wait(caught_up, "restored wallet history after the index upgrade", seconds=180)

def snapshot(wallet, accounts):
    rows = wallet.rpc("wallet.orchard.listaccounts", {})["accounts"]
    result = {}
    for account in accounts:
        wallet.synced(account)
        address = next(r["first_receive_address"] for r in rows if r["account"] == account)
        result[account] = (address, wallet.rpc("wallet.orchard.getbalance",
                                             {"account": account})["confirmed_una"])
    return result

def acceptance(miner, followers, txid, destination):
    tip = miner.rpc("getbestblockhash")
    wire = bytes.fromhex(miner.rpc("wallet.getrawtransaction", [txid])["hex"])
    if not wire:
        raise RuntimeError("empty signed transaction")
    for node in followers:
        follow(miner, node, "common parent")
        if node.rpc("getbestblockhash") != tip:
            raise RuntimeError("validators are on different pre-spend parents")
    (destination / (txid + ".bin")).write_bytes(wire)
    return dict(txid=txid, parent=tip, wire_sha256=hashlib.sha256(wire).hexdigest())

def confirmed_bytes(miner, peers, record, block):
    # Read back from the independently connected block on each version. A
    # matching txid alone would not compare all authorization/witness bytes.
    for node in [miner, *peers]:
        if node is not miner:
            follow(miner, node, "confirmed signed transaction")
        header = node.rpc("getblockheader", [block, True])
        if header["previousblockhash"] != record["parent"]:
            raise RuntimeError("validator connected block to different parent")
        decoded = node.rpc("getblock", [block, 1])
        if record["txid"] not in decoded["tx"]:
            raise RuntimeError("spend absent from accepted block")
        wire = bytes.fromhex(node.rpc("wallet.getrawtransaction", [record["txid"]])["hex"])
        if hashlib.sha256(wire).hexdigest() != record["wire_sha256"]:
            raise RuntimeError("committed authorization differs from wallet's signed bytes")

def run(prior, candidate, rollback, destination):
    if digest(prior) != digest(rollback):
        raise ValueError("rollback daemon must match the funding daemon")
    if not __debug__:
        raise RuntimeError("wallet qualification requires Python assertions")
    destination.mkdir(parents=True, exist_ok=False)
    os.environ["DINERO_TEST_AUTOMATIC_STORAGE_UPGRADE"] = "1"
    wallet = WalletMiner(prior, prior)
    wallet.accounts = (3, 17)
    nodes = []
    records = []
    golden_fvk, golden_receive, _, change_receiver = (HERE / "zip32-regtest.txt").read_text().splitlines()
    try:
        wallet.start()
        for name, exe in (("prior", prior), ("candidate", candidate)):
            peer = Follower(exe, name, wallet.ports[1])
            nodes.append(peer)
            peer.start()
        if not wallet.rpc("wallet.createhd", [wallet.wallet, 12, "", wallet.password])["success"]:
            raise RuntimeError("failed to create isolated wallet")
        assert wallet.rpc("wallet.unlock", [wallet.password, 3600])["success"]
        wallet.refresh_wallet_binding()
        mine_to = wallet.rpc("wallet.getnewaddress", ["taproot", "qualification"])["address"]
        assert len(wallet.generate(101, mine_to)) == 101
        wallet.mine(mine_to)
        for peer in nodes:
            follow(wallet, peer, "historical prefix and activation")
        addresses = {a: wallet.rpc("wallet.orchard.createaccount", {"account": a})["address"] for a in wallet.accounts}

        def spend(kind, account, rid, payments, outputs=None):
            request = wallet.operation(account, f"{rid:064x}", payments, outputs)
            txid = wallet.ready(kind, request)
            record = acceptance(wallet, nodes, txid, destination)
            block = wallet.mine(mine_to)
            confirmed_bytes(wallet, nodes, record, block)
            if wallet.accounts == (0,):
                wallet.wait(lambda: wallet.rpc("wallet.orchard.recoveraccount0", {}).get("complete"),
                            "advance restored wallet to spend block", seconds=180)
            wallet.confirmed(account, request["request_id"], txid, block, wallet.rpc("getblockcount"))
            records.append(dict(**record, block=block))

        # The independent recovery wallet has never opened on any node. Its
        # pre-upgrade note is funded using the committed account-zero address.
        spend("shield", 3, 1, [{"address": addresses[17], "amount_una": 200000, "memo_hex": "ca01"},
                               {"address": golden_receive, "amount_una": 70000, "memo_hex": "ca02"}])
        before = snapshot(wallet, wallet.accounts)
        assert before[17] == (addresses[17], 200000)
        wallet.binary = str(candidate)
        wallet.restart()
        assert snapshot(wallet, wallet.accounts) == before
        spend("spend", 17, 2, [{"address": addresses[3], "amount_una": 100000, "memo_hex": "ca03"}], [])
        after = snapshot(wallet, wallet.accounts)
        assert after[3] == (addresses[3], 100000)
        wallet.binary = str(rollback)
        wallet.restart()
        assert snapshot(wallet, wallet.accounts) == after
        spend("spend", 3, 3, [{"address": addresses[17], "amount_una": 80000}], [])

        wallet.binary = str(candidate)
        wallet.restart()
        wallet.wallet = "zip32-recovery"
        wallet.accounts = (0,)
        result = wallet.rpc("wallet.restore", {"name": wallet.wallet, "mnemonic": MNEMONIC, "rescan": False})
        assert result["success"]
        assert wallet.rpc("wallet.encrypt", [wallet.password])["success"]
        unlocked = wallet.rpc("wallet.unlock", [wallet.password, 3600])
        assert unlocked["success"]
        # The first wallet owns this folder's v2 wallet index, so the restored
        # one is told to upgrade before any of its history is read.
        assert unlocked.get("recovery_mode") == "upgrade_required"
        upgrade_wallet_index(wallet)
        wallet.wait(lambda: restored_at_tip(wallet, records[-1]["block"]),
                    "restore historical account zero", seconds=180)
        assert snapshot(wallet, [0])[0] == (golden_receive, 70000)
        assert wallet.rpc("wallet.orchard.exportviewingkey", {
            "account": 0, "reveals_all_payments": True})["viewing_key"] == golden_fvk
        spend("spend", 0, 4, [{"address": addresses[17], "amount_una": 50000}], [])
        seen = wallet.rpc("wallet.orchard.listreceived", {"account": 0})["received"]
        assert any(r["txid"] == records[-1]["txid"] and r["scope"] == "internal" and
                   r["amount_una"] == 10000 and r["recipient_hex"] == change_receiver for r in seen)
        # The prior binary and candidate must independently replay the entire
        # persisted prefix, including the original old funding and each spend.
        for peer in nodes:
            peer.stop()
            peer.start(["--reindex"])
            follow(wallet, peer, "reindexed historical decisions", seconds=300)
        report = dict(transactions=records, final_chain=state(wallet),
                      binaries={name: digest(path) for name, path in (
                          ("prior", prior), ("candidate", candidate), ("rollback", rollback))})
        (destination / "core-wallet.json").write_text(json.dumps(report, indent=2) + "\n")
    finally:
        clean_wallets([*nodes, wallet])

if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    for name in ("prior", "candidate", "rollback", "output"):
        ap.add_argument(name, type=Path)
    a = ap.parse_args()
    run(a.prior.resolve(), a.candidate.resolve(), a.rollback.resolve(), a.output.resolve())
