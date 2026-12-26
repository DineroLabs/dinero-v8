#!/usr/bin/env python3
"""Check the migration balance rejection on regtest validators loaded from a snapshot."""
import argparse
from contextlib import ExitStack
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

from test_dinero_migration_conservation import CatalogNode, read_reserve
from test_orchard_daemon_wallet_cycle import RpcError


if not __debug__:
    raise RuntimeError("Regtest assertions require unoptimized Python")


def run(source, daemon, migrator, fixture, pair, directory):
    previous = json.loads((pair / "result.json").read_text())
    rows = [json.loads(line) for line in (pair / "public-blocks.jsonl").read_text().splitlines()]
    assert [row["height"] for row in rows] == list(range(1, 121))
    for row in rows[:-1]:
        assert source.rpc("submitblock", [row["hex"]]) == {}
    assert source.rpc("getbestblockhash") == previous["parent"]
    assert read_reserve(source, 119, previous["parent"]) == 50000
    snapshot = directory / "parent.snapshot"
    assert source.rpc("blockchain.dumptxoutset", [str(snapshot)])["base_height"] == 119
    compact_snapshot = directory / "parent-compact.snapshot"
    assert source.rpc("blockchain.dumptxoutset", [str(compact_snapshot), "compact"])["base_height"] == 119
    assert source.rpc("submitblock", [rows[-1]["hex"]]) == {}
    assert source.rpc("getbestblockhash") == previous["balanced_block"]
    assert source.rpc("wallet.createhd", [source.wallet, 12, "", source.password])["success"]
    assert source.rpc("wallet.unlock", [source.password, 3600])["success"]
    address = source.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    for _ in range(8):
        source.mine(address)
    source.stop()

    control = directory / "balanced-block.bin"
    control.write_bytes(bytes.fromhex(rows[-1]["hex"]))
    excess = directory / "extra-una-block.bin"
    output = subprocess.check_output([fixture, snapshot, control, pair / "balanced.bin",
                                      pair / "extra-una.bin", excess], text=True)
    assert "block_coin_binding_status=8" in output

    results = []
    for profile, flags in (("full", ()),
                           ("stateless", ("--utreexo-stateless=1", "--utreexo-bridge=0",
                                          f"--assumeutxo_snapshot={compact_snapshot}"))):
        node = CatalogNode(daemon, migrator)
        completed = False
        try:
            # The marker is public chain identity. A compact validator must
            # start root-only with no prior full chainstate, while both nodes
            # need the verified selected header catalog for the buried base.
            shutil.copyfile(source.datadir / "regtest-pow-profile",
                            node.datadir / "regtest-pow-profile")
            shutil.copytree(source.datadir / "headers", node.datadir / "headers")
            node.start(("--assumeutxo_forward_connect=1", "--utreexo.checkpoint_interval=1", *flags))
            selected_snapshot = compact_snapshot if profile == "stateless" else snapshot
            if node.rpc("getblockcount") == 0:
                loaded = node.rpc("blockchain.loadtxoutset", [str(selected_snapshot)])
                assert loaded["snapshot_valid"] and loaded["base_height"] == 119
            assert node.rpc("getbestblockhash") == previous["parent"]
            assert read_reserve(node, 119, previous["parent"]) == 50000
            try:
                accepted = node.raw("submitblock", [excess.read_bytes().hex()])
            except RpcError as error:
                assert (error.code, error.rpc_message) == (-32603, "Orchard authorization refused"), str(error)
            else:
                raise AssertionError(f"{profile} snapshot node accepted an inflated migration: {accepted!r}")
            assert node.rpc("getbestblockhash") == previous["parent"]
            assert read_reserve(node, 119, previous["parent"]) == 50000
            assert node.raw("submitblock", [rows[-1]["hex"]]) == {}
            assert node.rpc("getbestblockhash") == previous["balanced_block"]
            assert read_reserve(node, 120, previous["balanced_block"]) == 31748
            results.append(dict(profile=profile, snapshot_base=119, rejected_excess=True,
                                reserve_after_rejection_una=50000, accepted_control=True,
                                reserve_after_control_una=31748))
            print(f"PASS {profile} snapshot node rejected the extra una and accepted the balanced control", flush=True)
            completed = True
        finally:
            if node.process is not None and node.process.poll() is None:
                node.stop()
            if completed:
                shutil.rmtree(node.root)
            else:
                print(f"Snapshot node diagnostics: {node.root}", flush=True)
    return dict(network="regtest", parent=previous["parent"], profiles=results)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("block_fixture", type=Path)
    parser.add_argument("pair", type=Path)
    parser.add_argument("--report", type=Path)
    args = parser.parse_args()
    with ExitStack() as stack:
        directory = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        source = CatalogNode(args.daemon, args.storage_migrator)
        stack.callback(shutil.rmtree, source.root)
        stack.callback(lambda: source.stop() if source.process is not None else None)
        source.start()
        result = run(source, args.daemon, args.storage_migrator, args.block_fixture.resolve(),
                     args.pair.resolve(), directory)
    if args.report:
        args.report.write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
