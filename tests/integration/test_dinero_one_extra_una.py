#!/usr/bin/env python3
"""Check a one-una excess and its balanced control against the same live regtest note."""
import argparse
from contextlib import ExitStack
from hashlib import sha256
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

from test_dinero_migration_conservation import CatalogNode, coinbase_amount, follow, read_reserve, write_public_blocks
from test_orchard_daemon_wallet_cycle import RpcError

if not __debug__:
    raise RuntimeError("Regtest audit assertions require unoptimized Python")

# First external Orchard receiver for the published test spending key [7; 32].
RECEIVER = "rdinorch1q9z4jq5updwml9quttgcrf073azmx33s72wserwcmswvx4ensm6pdjejgye32mtj8h67vtght5qdw"
SUITE = Path(__file__).resolve().parents[2] / "rust/shielded_fork"


def paired_fixtures(funding, directory):
    # In profile 1 the length-prefixed historical bundle precedes the u32 locktime. The node
    # already verified this funding transaction in its height-103 block.
    assert funding[:15] == b"\x07\0\0\0\0\0DNORCHTX\x01"
    assert struct.unpack_from("<I", funding, 15)[0] == len(funding) - 19
    assert funding.count(b"DNORCH01") == 1
    pos = funding.index(b"DNORCH01")
    length, = struct.unpack_from("<I", funding, pos - 4)
    assert pos + length + 4 == len(funding)
    (directory / "funding.bundle").write_bytes(funding[pos:pos + length])
    env = dict(os.environ, CARGO_NET_OFFLINE="true", CARGO_HOME=str(SUITE / "build/cargo-home"),
               CARGO_TARGET_DIR=str(SUITE / "build/target"), DINERO_AUDIT_REGTEST_FIXTURES=str(directory))
    case = "wallet::tests::paired_migrations_from_live_regtest_funding"
    output = subprocess.check_output(
        ["cargo", "test", "--release", "--frozen", "--lib", "--", "--ignored", "--exact", case],
        cwd=SUITE, env=env, text=True)
    assert f"test {case} ... ok" in output and "1 passed; 0 failed" in output
    return [(directory / name).read_bytes() for name in ("extra-una.bin", "balanced.bin")]


def check_refusal(node, rejected):
    try:
        node.rpc("mempool.sendrawtransaction", [rejected.hex()])
    except RpcError as err:
        assert (err.code, err.rpc_message) == (-25, "txn-validation-failed: Orchard authorization refused"), str(err)
        return {"rpc_code": err.code, "message": err.rpc_message}
    raise AssertionError("Core accepted a one-una excess")


def run(miner, observer, directory):
    assert miner.rpc("wallet.createhd", [miner.wallet, 12, "", miner.password])["success"]
    assert miner.rpc("wallet.unlock", [miner.password, 3600])["success"]
    miner.refresh_wallet_binding()
    address = miner.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    miner.generate(101, address)
    miner.mine(address)
    for account in (3, 17):
        miner.rpc("wallet.orchard.createaccount", {"account": account})
        miner.synced(account)
    request = miner.operation(3, "b8" + "00" * 31, [{"address": RECEIVER, "amount_una": 50000}])
    request["fee_una"] = 50000
    txid = miner.ready("shield", request)
    funded = miner.mine(address)
    assert miner.rpc("getblock", [funded, 1])["tx"][1:] == [txid]
    funding = bytes.fromhex(miner.rpc("wallet.getrawtransaction", [txid, False])["hex"])
    rejected, balanced = paired_fixtures(funding, directory)
    while miner.rpc("getblockcount") < 119:
        miner.mine(address)
    follow(observer, miner, 119)
    parent = observer.rpc("getbestblockhash")
    assert not observer.rpc("getrawmempool")
    assert read_reserve(observer, 119, parent) == 50000
    subsidy = coinbase_amount(observer, parent)
    reason = check_refusal(observer, rejected)
    assert not observer.rpc("getrawmempool") and observer.rpc("getbestblockhash") == parent
    assert read_reserve(observer, 119, parent) == 50000
    accepted_id = sha256(sha256(balanced).digest()).digest()[::-1].hex()
    assert accepted_id in str(observer.rpc("mempool.sendrawtransaction", [balanced.hex()]))
    assert observer.rpc("getrawmempool") == [accepted_id]
    assert read_reserve(observer, 119, parent) == 50000
    block = observer.mine(address)
    assert miner.rpc("submitblock", [observer.rpc("getblock", [block, 0])]) == {}
    for node in (miner, observer):
        assert node.rpc("getbestblockhash") == block and node.rpc("getblockcount") == 120
        assert node.rpc("getblock", [block, 1])["tx"][1:] == [accepted_id]
        assert read_reserve(node, 120, block) == 31748
        assert coinbase_amount(node, block) == subsidy + 18252
    result = dict(network="regtest", parent_height=119, parent=parent, funding_txid=txid,
                  pow_profile=observer.pow_profile, debit_una=50000, public_fee_una=18252,
                  attempted_credit_una=31749, balanced_credit_una=31748, excess_una=1,
                  rejected_txid=sha256(sha256(rejected).digest()).digest()[::-1].hex(),
                  rejected_frame_bytes=len(rejected), rejected_frame_sha256=sha256(rejected).hexdigest(),
                  exit_proof_and_spend_signatures="passed", credit_proof_and_spend_signatures="passed",
                  joint_binding_verification="BindingSignature (8)", daemon_rejection=reason,
                  mempool_size_after_rejection=0, reserve_before_una=50000, reserve_after_rejection_una=50000,
                  same_historical_nullifier_and_anchor=True, balanced_txid=accepted_id, balanced_block=block,
                  balanced_height=120, balanced_reserve_una=31748, confirming_nodes=2)
    (directory / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print("PASS both leg proofs and spend signatures; binding verifier returned status 8 and Core refused admission", flush=True)
    print(f"PASS same note and parent; balanced credit 31748 and fee 18252 confirmed by two nodes at {block}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("--evidence-dir", type=Path, help="new directory for synthetic public fixtures and results")
    args = parser.parse_args()
    with ExitStack() as stack:
        temp = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        miner, observer = [CatalogNode(args.daemon, args.storage_migrator) for _ in range(2)]
        for node in (miner, observer):
            stack.callback(shutil.rmtree, node.root)
            stack.callback(node.stop)
            node.start()
        run(miner, observer, temp)
        if args.evidence_dir:
            write_public_blocks(observer, temp / "public-blocks.jsonl", 120, {})
            shutil.copytree(temp, args.evidence_dir)


if __name__ == "__main__":
    main()
