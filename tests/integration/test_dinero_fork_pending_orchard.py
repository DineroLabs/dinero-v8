#!/usr/bin/env python3
"""An old Orchard payment pending at the Option B fork must leave the mempool."""
import argparse
from contextlib import ExitStack
import json
from pathlib import Path
import shutil
import tempfile

from test_dinero_migration_conservation import CatalogNode, follow


if not __debug__:
    raise RuntimeError("Regtest assertions require unoptimized Python")


def run(owner, miner):
    assert owner.rpc("wallet.createhd", [owner.wallet, 12, "", owner.password])["success"]
    assert owner.rpc("wallet.unlock", [owner.password, 3600])["success"]
    owner.refresh_wallet_binding()
    address = owner.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    owner.generate(101, address)
    owner.mine(address)
    owner.rpc("wallet.orchard.createaccount", {"account": 3})
    owned = owner.rpc("wallet.orchard.createaccount", {"account": 17})["address"]
    for account in (3, 17):
        owner.synced(account)
    funding = owner.operation(17, "d8" + "00" * 31,
                              [{"address": owned, "amount_una": 100000}])
    funding["fee_una"] = 50000
    owner.ready("shield", funding)
    owner.mine(address)
    while owner.rpc("getblockcount") < 118:
        owner.mine(address)
    follow(miner, owner, 118)

    # Build while the next candidate height is still 119, under the old
    # Orchard profile. The other node mines the fork without this pending tx.
    pending_request = owner.operation(3, "e8" + "00" * 31,
                                      [{"address": owned, "amount_una": 50000}])
    pending_request["fee_una"] = 50000
    pending = owner.ready("shield", pending_request)
    assert owner.rpc("wallet.getrawtransaction", [pending, True])["format"] == "orchard"
    assert owner.rpc("getrawmempool") == [pending]
    miner_address = address
    first = miner.mine(miner_address)
    assert owner.rpc("submitblock", [miner.rpc("getblock", [first, 0])]) == {}
    assert owner.rpc("getblockcount") == 119
    assert owner.rpc("getrawmempool") == []  # No block from now on can take it.
    fork = miner.mine(miner_address)
    assert owner.rpc("submitblock", [miner.rpc("getblock", [fork, 0])]) == {}
    assert owner.rpc("getblockcount") == 120
    assert owner.rpc("getrawmempool") == []

    owner.synced(17)
    quote = owner.rpc("wallet.orchard.migrationinfo", {"account": 17})
    assert quote["orchard_balance_una"] == 100000
    migrated = owner.rpc("wallet.orchard.migrate", {"account": 17, "quote": quote["quote"]})
    assert migrated["admitted"]
    raw = owner.rpc("wallet.getrawtransaction", [migrated["txid"], False])["hex"]
    assert migrated["txid"] in str(miner.rpc("mempool.sendrawtransaction", [raw]))
    confirmed = miner.mine(miner_address)
    assert owner.rpc("submitblock", [miner.rpc("getblock", [confirmed, 0])]) == {}
    assert owner.rpc("getbestblockhash") == confirmed
    print("PASS old Orchard pending at height 118 evicted by the last block before the Option B fork", flush=True)
    print("PASS private migration admitted and mined after fork eviction", flush=True)
    return dict(network="regtest", pending_old_txid=pending, first_old_height=119, evicted_at_height=119,
                fork_height=120, fork_block=fork, mempool_after_fork=[],
                fresh_migration_txid=migrated["txid"], fresh_migration_block=confirmed)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("--report", type=Path)
    args = parser.parse_args()
    with ExitStack() as stack:
        owner, miner = [CatalogNode(args.daemon, args.storage_migrator) for _ in range(2)]
        for node in (owner, miner):
            stack.callback(shutil.rmtree, node.root)
            stack.callback(node.stop)
            node.start()
        result = run(owner, miner)
    if args.report:
        args.report.write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
