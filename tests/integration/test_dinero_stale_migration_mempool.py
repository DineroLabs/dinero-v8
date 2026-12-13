#!/usr/bin/env python3
"""A mined competing migration must release the old note's pending reservation."""
import argparse
from contextlib import ExitStack
from hashlib import sha256
import json
from pathlib import Path
import shutil
import tempfile

from test_dinero_migration_conservation import CatalogNode, follow, read_reserve
from test_dinero_one_extra_una import RECEIVER, paired_fixtures


if not __debug__:
    raise RuntimeError("Regtest assertions require unoptimized Python")


def txid(raw):
    return sha256(sha256(raw).digest()).digest()[::-1].hex()


def run(miner, observer, directory):
    assert miner.rpc("wallet.createhd", [miner.wallet, 12, "", miner.password])["success"]
    assert miner.rpc("wallet.unlock", [miner.password, 3600])["success"]
    miner.refresh_wallet_binding()
    address = miner.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    miner.generate(101, address)
    miner.mine(address)
    miner.rpc("wallet.orchard.createaccount", {"account": 3})
    second = miner.rpc("wallet.orchard.createaccount", {"account": 17})["address"]
    for account in (3, 17):
        miner.synced(account)

    external = miner.operation(3, "b8" + "00" * 31,
                               [{"address": RECEIVER, "amount_una": 50000}])
    external["fee_una"] = 50000
    funding_txid = miner.ready("shield", external)
    funding_block = miner.mine(address)
    assert miner.rpc("getblock", [funding_block, 1])["tx"][1:] == [funding_txid]
    funding = bytes.fromhex(miner.rpc("wallet.getrawtransaction", [funding_txid, False])["hex"])
    rejected, pending = paired_fixtures(funding, directory)
    alternate = (directory / "alternate.bin").read_bytes()
    assert len({txid(raw) for raw in (pending, alternate, rejected)}) == 3

    independent = miner.operation(17, "c8" + "00" * 31,
                                  [{"address": second, "amount_una": 100000}])
    independent["fee_una"] = 50000
    miner.ready("shield", independent)
    miner.mine(address)
    while miner.rpc("getblockcount") < 119:
        miner.mine(address)
    follow(observer, miner, 119)
    parent = miner.rpc("getbestblockhash")
    reserve_before = read_reserve(observer, 119, parent)
    assert reserve_before == 150000

    assert txid(pending) in str(observer.rpc("mempool.sendrawtransaction", [pending.hex()]))
    assert observer.rpc("getrawmempool") == [txid(pending)]
    assert txid(alternate) in str(miner.rpc("mempool.sendrawtransaction", [alternate.hex()]))
    block = miner.mine(address)
    assert miner.rpc("getblock", [block, 1])["tx"][1:] == [txid(alternate)]
    assert observer.rpc("submitblock", [miner.rpc("getblock", [block, 0])]) == {}
    assert observer.rpc("getbestblockhash") == block
    assert observer.rpc("getrawmempool") == []
    assert read_reserve(observer, 120, block) == reserve_before - 18252

    miner.synced(17)
    quote = miner.rpc("wallet.orchard.migrationinfo", {"account": 17})
    assert quote["orchard_balance_una"] == 100000
    independent_tx = miner.rpc("wallet.orchard.migrate",
                               {"account": 17, "quote": quote["quote"]})
    assert independent_tx["admitted"]
    fresh = miner.rpc("wallet.getrawtransaction", [independent_tx["txid"], False])["hex"]
    assert independent_tx["txid"] in str(observer.rpc("mempool.sendrawtransaction", [fresh]))
    assert observer.rpc("getrawmempool") == [independent_tx["txid"]]
    next_block = miner.mine(address)
    assert observer.rpc("submitblock", [miner.rpc("getblock", [next_block, 0])]) == {}
    assert observer.rpc("getblock", [next_block, 1])["tx"][1:] == [independent_tx["txid"]]
    result = dict(network="regtest", parent=parent, pending_txid=txid(pending),
                  confirmed_competitor_txid=txid(alternate), competitor_block=block,
                  mempool_after_competitor=[], fresh_private_txid=independent_tx["txid"],
                  fresh_private_block=next_block, reserve_before_una=reserve_before,
                  reserve_after_competitor_una=reserve_before - 18252)
    (directory / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print("PASS competing migration evicted from observer mempool on regtest", flush=True)
    print("PASS independent private migration admitted and mined after the conflict", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("--evidence-dir", type=Path)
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
            shutil.copytree(temp, args.evidence_dir)


if __name__ == "__main__":
    main()
