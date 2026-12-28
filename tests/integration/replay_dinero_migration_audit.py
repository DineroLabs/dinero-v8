#!/usr/bin/env python3
"""Replay both public audit histories, checking the saved negative at its original parent."""
import argparse
from contextlib import ExitStack
from hashlib import sha256
import json
from pathlib import Path
import shutil

from test_dinero_migration_conservation import CatalogNode, read_reserve
from test_dinero_one_extra_una import check_refusal


def check_pair(node, pair, result):
    parent = node.rpc("getbestblockhash")
    assert parent == result["parent"] and read_reserve(node, 119, parent) == 50000
    rejected = (pair / "extra-una.bin").read_bytes()
    assert sha256(rejected).hexdigest() == result["rejected_frame_sha256"]
    assert check_refusal(node, rejected) == result["daemon_rejection"]
    assert not node.rpc("getrawmempool")
    assert node.rpc("getbestblockhash") == parent and read_reserve(node, 119, parent) == 50000
    balanced = (pair / "balanced.bin").read_bytes()
    assert result["balanced_txid"] in str(node.rpc("mempool.sendrawtransaction", [balanced.hex()]))


def run(args, path, expected, end, pair_result=None):
    with ExitStack() as stack:
        node = CatalogNode(args.daemon, args.storage_migrator)
        stack.callback(shutil.rmtree, node.root)
        stack.callback(node.stop)
        node.start()
        count = 0
        with path.open() as blocks:
            for count, line in enumerate(blocks, 1):
                row = json.loads(line)
                assert count == row["height"]
                if pair_result and count == 120:
                    check_pair(node, path.parent, pair_result)
                assert node.rpc("submitblock", [row["hex"]]) == {}
                assert node.rpc("getbestblockhash") == row["block"]
                if count in expected:
                    block, reserve = expected[count]
                    assert row["block"] == block and read_reserve(node, count, block) == reserve
        assert count == end and node.rpc("getblockcount") == end
        print(f"PASS {end} public regtest blocks; reserve verified at heights {sorted(expected)}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("evidence", type=Path)
    args = parser.parse_args()
    evidence = args.evidence.resolve()
    audit = json.loads((evidence / "conservation-regtest.json").read_text())
    assert audit["network"] == "regtest"
    expected = {row["height"]: (row["block"], row["observer_reserve_una"]) for row in audit["checkpoints"]}
    run(args, evidence / "conservation-blocks.jsonl", expected, 123)
    pair = evidence / "one-extra-una"
    res = json.loads((pair / "result.json").read_text())
    assert res["network"] == "regtest"
    run(args, pair / "public-blocks.jsonl", {119: (res["parent"], 50000), 120: (res["balanced_block"], 31748)}, 120, res)


if __name__ == "__main__":
    main()
