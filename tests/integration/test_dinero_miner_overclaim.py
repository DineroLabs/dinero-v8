#!/usr/bin/env python3
"""Submit a block claiming one extra una of coinbase reward at the same regtest parent."""
import argparse
from contextlib import ExitStack
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

from test_dinero_migration_conservation import CatalogNode, coinbase_amount, read_reserve
from test_dinero_one_extra_una_block import block_id
from test_orchard_daemon_wallet_cycle import RpcError


if not __debug__:
    raise RuntimeError("Regtest assertions require unoptimized Python")


def run(node, fixture, packet, directory):
    previous = json.loads((packet / "result.json").read_text())
    rows = [json.loads(row) for row in (packet / "public-blocks.jsonl").read_text().splitlines()]
    assert len(rows) == 120 and rows[-1]["block"] == previous["balanced_block"]
    for row in rows[:-1]:
        assert node.rpc("submitblock", [row["hex"]]) == {}
        assert node.rpc("getbestblockhash") == row["block"]
    parent = previous["parent"]
    assert node.rpc("getblockcount") == 119 and node.rpc("getbestblockhash") == parent
    assert read_reserve(node, 119, parent) == 50000
    subsidy = coinbase_amount(node, parent)
    recorded = bytes.fromhex(rows[-1]["hex"])
    control = directory / "balanced-block.bin"
    control.write_bytes(recorded)
    snapshot = directory / "parent.snapshot"
    assert node.rpc("blockchain.dumptxoutset", [str(snapshot)])["base_height"] == 119
    overclaim = directory / "overclaim-block.bin"
    output = subprocess.check_output(
        [fixture, snapshot, control, packet / "balanced.bin", packet / "extra-una.bin",
         directory / "extra-una-block.bin", overclaim], text=True)
    observed = dict(line.split("=", 1) for line in output.splitlines())
    assert observed["block_coin_reward_status"] == "Reward"
    bad = overclaim.read_bytes()
    assert block_id(bad) == observed["overclaim_block"]
    try:
        reply = node.raw("submitblock", [bad.hex()])
    except RpcError as error:
        assert error.rpc_message == "Orchard block coin rules refused", str(error)
        rejection = dict(code=error.code, message=error.rpc_message)
    else:
        raise AssertionError(f"Core accepted an extra miner una: {reply!r}")
    assert node.rpc("getbestblockhash") == parent and node.rpc("getblockcount") == 119
    assert read_reserve(node, 119, parent) == 50000
    assert node.rpc("getrawmempool") == []
    assert node.raw("submitblock", [recorded.hex()]) == {}
    accepted = previous["balanced_block"]
    assert node.rpc("getbestblockhash") == accepted and node.rpc("getblockcount") == 120
    assert read_reserve(node, 120, accepted) == 31748
    assert coinbase_amount(node, accepted) == subsidy + 18252
    result = dict(network="regtest", parent=parent, overclaim_block=observed["overclaim_block"],
                  overclaim_una=1, rejection=rejection, reserve_after_rejection_una=50000,
                  balanced_control=accepted, reserve_after_control_una=31748)
    (directory / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print("PASS Core rejected the one-una miner overclaim and kept the 50,000 una reserve", flush=True)
    print("PASS balanced control accepted at the same parent", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("block_fixture", type=Path)
    parser.add_argument("pair", type=Path)
    parser.add_argument("--evidence-dir", type=Path)
    args = parser.parse_args()
    with ExitStack() as stack:
        temp = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        node = CatalogNode(args.daemon, args.storage_migrator)
        stack.callback(shutil.rmtree, node.root)
        stack.callback(node.stop)
        node.start()
        run(node, args.block_fixture.resolve(), args.pair.resolve(), temp)
        if args.evidence_dir:
            shutil.copytree(temp, args.evidence_dir)


if __name__ == "__main__":
    main()
