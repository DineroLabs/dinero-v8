#!/usr/bin/env python3
"""Replay the fixed audit pair as competing blocks on an isolated, enforced-PoW regtest."""
import argparse
from contextlib import ExitStack
from hashlib import sha256
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

from test_dinero_migration_conservation import CatalogNode, coinbase_amount, read_reserve
from test_orchard_daemon_wallet_cycle import RpcError

if not __debug__:
    raise RuntimeError("Regtest audit assertions require unoptimized Python")


def block_id(raw):
    return sha256(sha256(raw[:128]).digest()).hexdigest()


def checkpoint(node, height, tip, expected_una):
    assert node.rpc("getblockcount") == height
    assert node.rpc("getbestblockhash") == node.rpc("getblockhash", [height]) == tip
    balance = read_reserve(node, height, tip)
    assert balance == expected_una, (height, tip, balance)
    assert node.rpc("getrawmempool") == []
    return dict(height=height, block=tip, reserve_una=balance, mempool_size=0)


def run(node, builder, pair, temp):
    previous = json.loads((pair / "result.json").read_text())
    assert previous["network"] == "regtest" and node.pow_profile == previous["pow_profile"]
    negative = (pair / "extra-una.bin").read_bytes()
    assert sha256(negative).hexdigest() == previous["rejected_frame_sha256"]
    assert sha256(sha256(negative).digest()).digest()[::-1].hex() == previous["rejected_txid"]
    control = (pair / "balanced.bin").read_bytes()
    assert sha256(sha256(control).digest()).digest()[::-1].hex() == previous["balanced_txid"]
    rows = [json.loads(line) for line in (pair / "public-blocks.jsonl").read_text().splitlines()]
    assert [row["height"] for row in rows] == list(range(1, 121))
    for row in rows[:-1]:
        assert node.rpc("submitblock", [row["hex"]]) == {}
        assert node.rpc("getbestblockhash") == row["block"]
    parent = previous["parent"]
    before = checkpoint(node, 119, parent, 50000)
    subsidy = coinbase_amount(node, parent)

    recorded = bytes.fromhex(rows[-1]["hex"])
    control_id = block_id(recorded)
    assert rows[-1]["block"] == previous["balanced_block"] == control_id
    assert recorded.count(control) == 1
    recorded_file = temp / "balanced-block.bin"
    recorded_file.write_bytes(recorded)
    snapshot = temp / "parent.snapshot"
    assert node.rpc("blockchain.dumptxoutset", [str(snapshot)])["base_height"] == 119
    candidate_file = temp / "extra-una-block.bin"
    checked = subprocess.check_output([builder, snapshot, recorded_file, pair / "balanced.bin",
                                       pair / "extra-una.bin", candidate_file], text=True)
    observed = dict(line.split("=", 1) for line in checked.splitlines())
    candidate = candidate_file.read_bytes()
    candidate_id = block_id(candidate)
    assert candidate.count(negative) == 1 and len(candidate) == len(recorded)
    assert observed == dict(balanced_block_reproduced=control_id, excess_block=candidate_id,
                            block_coin_binding_status="8")

    try:
        reply = node.raw("submitblock", [candidate.hex()])
    except RpcError as error:
        assert (error.code, error.rpc_message) == (-32603, "Orchard authorization refused"), str(error)
        rejected = dict(code=error.code, message=error.rpc_message)
    else:
        raise AssertionError(f"expected Core to reject the one-extra-una block, received {reply!r}")
    after_rejection = checkpoint(node, 119, parent, 50000)
    node.stop()
    node.start()
    after_restart = checkpoint(node, 119, parent, 50000)
    accepted = node.raw("submitblock", [recorded.hex()])
    assert accepted == {}, accepted
    after_control = checkpoint(node, 120, control_id, 31748)
    assert node.rpc("getblock", [control_id, 0]) == recorded.hex()
    txids = node.rpc("getblock", [control_id, 1])["tx"]
    assert txids[1:] == [previous["balanced_txid"]]
    reward = coinbase_amount(node, control_id)
    assert reward - subsidy == before["reserve_una"] - after_control["reserve_una"] == 18252

    result = dict(network="regtest", pow_profile=node.pow_profile, submission="submitblock",
                  parent=before, after_rejection=after_rejection, after_restart=after_restart,
                  after_balanced_control=after_control,
                  negative=dict(block=candidate_id, block_sha256=sha256(candidate).hexdigest(),
                                bytes=len(candidate), migration_txid=previous["rejected_txid"],
                                migration_sha256=sha256(negative).hexdigest(),
                                fixture_debit_una=50000, fixture_credit_una=31749,
                                public_fee_una=18252, excess_una=1, rpc_error=rejected,
                                block_coin_error="BindingSignature", block_coin_status=8),
                  balanced=dict(block=control_id, block_sha256=sha256(recorded).hexdigest(),
                                bytes=len(recorded), migration_txid=txids[1],
                                migration_sha256=sha256(control).hexdigest(),
                                fixture_debit_una=50000, fixture_credit_una=31748, public_fee_una=18252,
                                rebuilt_byte_for_byte=True, rpc_result=accepted,
                                subsidy_una=subsidy, coinbase_una=reward))
    return candidate, result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("block_fixture", type=Path)
    parser.add_argument("pair", type=Path, help="one-extra-una directory in the audit packet")
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--write-evidence", type=Path, help="create a new evidence directory")
    group.add_argument("--check-evidence", type=Path, help="compare both outputs with saved evidence")
    args = parser.parse_args()
    with ExitStack() as stack:
        node = CatalogNode(args.daemon, args.storage_migrator)
        stack.callback(shutil.rmtree, node.root)
        stack.callback(node.stop)
        node.start()
        temp = Path(stack.enter_context(tempfile.TemporaryDirectory(dir=node.root)))
        block, result = run(node, args.block_fixture.resolve(), args.pair.resolve(), temp)
    if args.write_evidence:
        args.write_evidence.mkdir()
        (args.write_evidence / "extra-una-block.bin").write_bytes(block)
        (args.write_evidence / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    else:
        assert (args.check_evidence / "extra-una-block.bin").read_bytes() == block
        assert json.loads((args.check_evidence / "result.json").read_text()) == result
    print("PASS direct block rejected, block-coin BindingSignature (8), reserve 50000 before/after and after restart")
    print("PASS balanced control accepted on the same parent, height 120, reserve 31748, miner fee 18252")


if __name__ == "__main__":
    main()
