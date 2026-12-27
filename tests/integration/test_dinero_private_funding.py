#!/usr/bin/env python3
"""Public DIN enters the Dinero pool, and old requests caught by the switch let go of their coins."""
import argparse
from contextlib import ExitStack
import shutil
import struct

from test_dinero_migration_conservation import CatalogNode, coinbase_amount, follow, read_reserve
from test_orchard_daemon_wallet_cycle import RpcError

if not __debug__:
    raise RuntimeError("Regtest assertions require unoptimized Python")

FORK, RELEASE = 120, 130
FEE = 50000


def refused(node, method, params, code):
    """The message of a wallet call that must be refused for exactly this reason."""
    try:
        value = node.raw(method, params)
    except RpcError as error:
        detail = error.data.get("orchard") if isinstance(error.data, dict) else None
        assert detail and detail.get("error_code") == code, (method, code, str(error), error.data)
        return error.rpc_message
    raise AssertionError(f"{method} was not refused: {value}")


def request_id(number):
    return f"{number:02x}" + "00" * 31


def operations(node, account):
    return {entry["operation_id"]: entry for entry in node.synced(account)["operations"]}


def info(node, account):
    node.synced(account)
    return node.rpc("wallet.orchard.migrationinfo", {"account": account})


def balances(node, account):
    view = info(node, account)
    return view["orchard_balance_una"], view["dinero_balance_una"]


def request(node, account, number, payments, outputs=None):
    built = node.operation(account, request_id(number),
                           [{"address": a, "amount_una": v} for a, v in payments],
                           None if outputs is None else [{"address": a, "amount_una": v} for a, v in outputs])
    built["fee_una"] = FEE
    return built


def queue(node, kind, *args):
    built = request(node, *args)
    assert node.rpc("wallet.orchard.queue" + kind, built)["durable_state"] == "reserved"
    return built


def give(node, other, block):
    assert node.rpc("submitblock", [other.rpc("getblock", [block, 0])]) == {}
    assert node.rpc("getbestblockhash") == block


def replace(owner, miner, block, count):
    """Both nodes undo `block`; the miner builds `count` others in its place.

    They pay a new address: the old one, within the same second, would only
    rebuild the very block that was undone. The owner undoes it by itself
    because these nodes are offline, and a node picks up a waiting branch from
    its P2P tick."""
    other = owner.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    for node in (miner, owner):
        node.rpc("blockchain.invalidateblock", [block])
    height = miner.rpc("getblockcount")
    for _ in range(count):
        miner.mine(other)
    follow(owner, miner, height + count)


def migrate(node, account):
    quote = info(node, account)
    sent = node.rpc("wallet.orchard.migrate", {"account": account, "quote": quote["quote"]})
    assert sent["admitted"]
    return sent["txid"], quote


def prepare(owner, notes):
    """A wallet with public DIN and old private coins. Returns its addresses."""
    assert owner.rpc("wallet.createhd", [owner.wallet, 12, "", owner.password])["success"]
    if owner.password:
        assert owner.rpc("wallet.unlock", [owner.password, 3600])["success"]
    owner.refresh_wallet_binding()
    public = owner.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    owner.generate(101, public)
    owner.mine(public)
    old = {a: owner.rpc("wallet.orchard.createaccount", {"account": a})["address"] for a in (3, 17)}
    for account in old:
        owner.synced(account)
    owner.ready("shield", request(owner, 3, 1, [(old[a], v) for a, v in notes]), check_restart=False)
    owner.mine(public)
    new = {a: info(owner, a)["address"] for a in old}
    assert all(a.startswith("rdinsh1") for a in new.values()) and all(a.startswith("rdinorch1") for a in old.values())
    return public, old, new


def funding(owner, miner):
    public, old, new = prepare(owner, [(3, 400000), (17, 90000)])
    text = refused(owner, "wallet.orchard.queueshield", request(owner, 3, 2, [(new[3], 70000)]),
                   "new_private_address_early")
    assert f"block {FORK}" in text and "rdinorch1" in text, text
    refused(owner, "wallet.orchard.queuespend", request(owner, 3, 3, [(new[3], 70000)], []),
            "new_private_address_early")
    assert not {request_id(2), request_id(3)} & operations(owner, 3).keys()
    print("PASS a new private address is refused before the switch, with the block it works from", flush=True)

    saved = [("shield", queue(owner, "shield", 3, 4, [(old[3], 60000)])),
             ("spend", queue(owner, "spend", 3, 5, [(old[17], 140000)], []))]
    owner.generate(FORK - 1 - owner.rpc("getblockcount"), public)
    follow(miner, owner, FORK - 1)

    # The next block is the first of the Dinero pool. It takes no old payment.
    for kind, wanted in saved:
        text = refused(owner, "wallet.orchard.finish" + kind, wanted, "saved_plan_retired")
        assert "nothing was sent" in text
        assert wanted["request_id"] not in operations(owner, 3)
    print("PASS an unsigned old request is cancelled when asked for after the switch", flush=True)
    for kind, number, tail in (("shield", 6, None), ("spend", 7, [])):
        text = refused(owner, "wallet.orchard.queue" + kind, request(owner, 3, number, [(old[3], 60000)], tail),
                       "old_private_address")
        assert "rdinorch1" in text and "rdinsh1" in text, text
    text = refused(owner, "wallet.orchard.queuespend", request(owner, 3, 8, [], [(public, 60000)]),
                   "private_coins_need_update")
    assert "wallet.orchard.migrate" in text and "wallet.orchard.senddinero" in text, text
    assert not {request_id(n) for n in (6, 7, 8)} & operations(owner, 3).keys()
    print("PASS an old private address is refused from the switch on, with what to ask for instead", flush=True)

    # Its first transactions are public DIN entering the pool and old private
    # coins moving into it, among them the note the cancelled payment held.
    deposits = [250000, 130000]
    wanted = queue(owner, "shield", 3, 9, [(new[3], v) for v in deposits])
    owner.restart()  # between the saved request and its signature
    entry = operations(owner, 3)[wanted["request_id"]]
    assert entry["durable_state"] == "reserved" and not entry.get("txid"), entry
    deposited = owner.finish("shield", wanted)
    described = owner.rpc("wallet.getrawtransaction", [deposited, True])
    assert described["format"] == "dinero_private_funding" and described["fee_una"] == FEE
    raw = bytes.fromhex(described["hex"])
    assert struct.unpack_from("<BQ", raw, 19) == (4, FEE) and described["vin"]
    assert miner.rpc("mempool.sendrawtransaction", [raw.hex()])
    assert deposited in miner.rpc("getrawmempool")
    moved, quote = migrate(owner, 3)
    block = owner.mine(public)
    assert owner.rpc("getblockcount") == FORK
    follow(miner, owner, FORK)
    assert sorted(miner.rpc("getblock", [block, 1])["tx"][1:]) == sorted([deposited, moved])
    assert owner.rpc("getrawmempool") == []
    owner.confirmed(3, request_id(9), deposited, block, FORK)
    private = sum(deposits) + 400000 - quote["fee_una"]
    assert balances(owner, 3) == (0, private)
    assert read_reserve(miner, FORK, block) == read_reserve(owner, FORK, block) == private + 90000
    assert coinbase_amount(miner, block) - coinbase_amount(miner, miner.rpc("getblockhash", [FORK - 1])) \
        == FEE + quote["fee_una"]
    print("PASS public DIN entered the pool in its first block; both nodes agree on the reserve", flush=True)

    # The note that public DIN became is spent like any other: the payment
    # needs every note the account has.
    owner.mine(public)
    review = {"account": 3, "address": new[17], "amount_una": private - 20000}
    owner.synced(3)
    offer = owner.rpc("wallet.orchard.dineropaymentinfo", review)
    paid = owner.rpc("wallet.orchard.senddinero", {**review, "quote": offer["quote"]})["txid"]
    spent = owner.mine(public)
    follow(miner, owner, FORK + 2)
    assert miner.rpc("getblock", [spent, 1])["tx"][1:] == [paid]
    left = private - review["amount_una"] - offer["fee_una"]
    assert balances(owner, 3) == (0, left) and balances(owner, 17) == (90000, review["amount_una"])
    print("PASS a private payment spent the new notes", flush=True)

    # The switch block is undone. Its transactions return to the mempool and
    # the new branch takes each of them once, with nothing lost or doubled.
    replace(owner, miner, block, 4)
    blocks = [owner.rpc("getblock", [owner.rpc("getblockhash", [h]), 1]) for h in range(FORK, FORK + 4)]
    assert block not in [b["hash"] for b in blocks]
    assert sorted(blocks[0]["tx"][1:]) == sorted([deposited, moved]), blocks[0]["tx"]
    assert [t for b in blocks[1:] for t in b["tx"][1:]] == [paid]
    assert owner.rpc("getrawmempool") == miner.rpc("getrawmempool") == []
    owner.confirmed(3, request_id(9), deposited, blocks[0]["hash"], FORK)
    assert balances(owner, 3) == (0, left) and balances(owner, 17) == (90000, review["amount_una"])
    last = FORK + 3
    assert read_reserve(miner, last, blocks[3]["hash"]) == read_reserve(owner, last, blocks[3]["hash"]) \
        == private + 90000 - offer["fee_una"]
    print("PASS replacing the switch block keeps every coin", flush=True)


def pending(owner, miner):
    # Old payments that no block takes before the switch: a signed shield and a
    # signed unshield, and four that are only saved. These fill every proof slot.
    public, old, new = prepare(owner, [(17, 300000), (17, 200000), (17, 100000)])
    owner.generate(FORK - 3 - owner.rpc("getblockcount"), public)
    follow(miner, owner, FORK - 3)
    signed = [owner.ready("shield", request(owner, 3, 11, [(old[3], 60000)]), check_restart=False),
              owner.ready("spend", request(owner, 17, 12, [], [(public, 240000)]), check_restart=False)]
    for number in (13, 14, 15):
        queue(owner, "shield", 3, number, [(old[3], 60000)])
    queue(owner, "spend", 17, 16, [(old[3], 140000)], [])
    shields, spends = {request_id(n) for n in (11, 13, 14, 15)}, {request_id(n) for n in (12, 16)}
    assert sorted(owner.rpc("getrawmempool")) == sorted(signed)
    for _ in range(3):
        give(owner, miner, miner.mine(public))
    assert owner.rpc("getblockcount") == FORK and owner.rpc("getrawmempool") == []
    quote = info(owner, 17)
    assert quote["orchard_balance_una"] == 600000 == quote["receiving_una"] + quote["fee_una"], quote

    def waiting():
        return shields & operations(owner, 3).keys(), spends & operations(owner, 17).keys()

    def expired(account):
        listed = owner.synced(account)["expired"]
        assert len(listed) == len({row["operation_id"] for row in listed}), listed
        return {(row["operation_id"], row["kind"], row["txid"]) for row in listed}

    # A short reorganisation after the switch changes nothing for them.
    replaced = miner.mine(public)
    give(owner, miner, replaced)
    replace(owner, miner, replaced, 2)
    assert waiting() == (shields, spends)
    owner.generate(RELEASE - 1 - owner.rpc("getblockcount"), public)
    assert waiting() == (shields, spends) and not expired(3) and not expired(17)
    # The four shields hold 100 DIN each: this deposit needs at least three of them.
    shown = owner.rpc("wallet.getbalance")
    assert shown["locked"] == 400, shown
    most = round((shown["spendable"] + shown["locked"]) * 100_000_000) - 15_000_000_000
    try:
        queue(owner, "shield", 3, 20, [(new[3], most)])
        raise AssertionError("the coins of the old payments were free too early")
    except RpcError as error:
        assert "nsufficient" in error.rpc_message, error.rpc_message
    # The wallet is locked when that block arrives and catches up on four at once.
    assert owner.rpc("wallet.lock")["success"]
    owner.generate(4, public)
    assert owner.rpc("getblockcount") == RELEASE + 3
    assert owner.rpc("wallet.unlock", [owner.password, 3600])["success"]
    assert waiting() == (set(), set())
    rows = {row["txid"]: row for row in owner.rpc("wallet.listtransactions", [1000])}
    assert rows[signed[0]]["status"] == "Expired", rows[signed[0]]
    assert sum(row.get("status") == "Expired" for row in rows.values()) == 1
    sent = dict(zip((request_id(11), request_id(12)), signed))
    gone = {3: {(i, "shield", sent.get(i)) for i in shields}, 17: {(i, "spend", sent.get(i)) for i in spends}}
    assert {account: expired(account) for account in gone} == gone
    print("PASS old payments that missed the switch let go of their coins ten blocks later", flush=True)

    # Undoing the block that let go of them does not bring them back.
    follow(miner, owner, RELEASE + 3)
    replace(owner, miner, owner.rpc("getblockhash", [RELEASE]), 5)
    assert waiting() == (set(), set())
    assert {account: expired(account) for account in gone} == gone
    assert sorted(row["txid"] for row in owner.rpc("wallet.listtransactions", [1000])
                  if row.get("status") == "Expired") == signed[:1]
    print("PASS a branch change does not bring them back", flush=True)

    # Their coins and notes can be spent, without a restart.
    wanted = queue(owner, "shield", 3, 20, [(new[3], most)])
    moved, quote = migrate(owner, 17)
    deposited = owner.finish("shield", wanted)
    owner.restart()
    block = owner.mine(public)
    last = owner.rpc("getblockcount")
    follow(miner, owner, last)
    assert sorted(miner.rpc("getblock", [block, 1])["tx"][1:]) == sorted([deposited, moved])
    assert balances(owner, 3) == (0, most)
    assert balances(owner, 17) == (0, 600000 - quote["fee_una"])
    assert read_reserve(miner, last, block) == read_reserve(owner, last, block) \
        == most + 600000 - quote["fee_una"]
    rows = {row["txid"]: row for row in owner.rpc("wallet.listtransactions", [1000])}
    assert rows[signed[0]]["status"] == "Expired" and rows[deposited].get("status") != "Expired"
    print("PASS the coins and notes they held were spent again", flush=True)


CASES = {"funding": funding, "pending": pending}


class Owner(CatalogNode):
    def finish(self, kind, request):
        """Wait for the proof of a queued request, then sign and send it."""
        result = {}

        def finished():
            try:
                result.update(self.rpc("wallet.orchard.finish" + kind, request))
                return True
            except RpcError as error:
                detail = error.data.get("orchard") if isinstance(error.data, dict) else None
                if detail and detail.get("proof_state") in ("queued", "running"):
                    return False
                raise
        self.wait(finished, f"{kind} proof and admission", seconds=180)
        assert result["admitted"] is True and result["durable_state"] == "signed", result
        return result["txid"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("--case", choices=CASES, action="append")
    args = parser.parse_args()
    for case in args.case or CASES:
        with ExitStack() as stack:
            owner, miner = [Owner(args.daemon, args.storage_migrator) for _ in range(2)]
            for node in (owner, miner):
                stack.callback(shutil.rmtree, node.root)
                stack.callback(node.stop)
                node.start()
            CASES[case](owner, miner)


if __name__ == "__main__":
    main()
