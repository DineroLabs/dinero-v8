#!/usr/bin/env python3
"""An older copy of a wallet or of the chain data is put back beside newer files.

After the copy the wallet paid privately and publicly, gave out new addresses,
received on them and followed a change of the chain. With the older copy it must
show all of that again by itself and go on; the user only gives the password.

  file      The whole wallets folder of some blocks ago comes back.
  only      Only the wallet's own file. The store of its quantum-safe keys stays.
  plain     As `only`, for a wallet without a password. No coin came to its
            newest quantum-safe address so far.
  chain     The chain data comes back, and the wallet is the newer one.
  gone      The chain data is deleted. The wallet's last block has lost its
            place in the chain meanwhile, and no other node has it any more.
  file-v3   As `file`, in a folder with the upgraded wallet index.
  before-v3 As `file-v3`, and the copy is from before that upgrade. The wallet
            gave out more new addresses since than the upgrade itself prepares.
  plain-v3  As `before-v3`, for a wallet without a password. Only the wallet's
            own file comes back, so its quantum-safe keys are newer.
  chain-v3  As `chain`, in such a folder.
  gone-v3   As `gone`, in such a folder. The new one has to be upgraded again,
            and the wallet says so.
  rescan    Nothing comes back. The user rescans a healthy wallet, whose chain
            has blocks with private payments, and nothing changes.
"""
import argparse
from contextlib import ExitStack
from pathlib import Path
import shutil

from test_dinero_private_funding import prepare, request
from test_dinero_restored_wallet import upgrade_index
from test_dinero_unupgraded_miner import PeerNode
from test_orchard_daemon_wallet_cycle import RpcError

if not __debug__:
    raise RuntimeError("Regtest assertions require unoptimized Python")

ACCOUNTS = (3, 17)
ELSEWHERE = "rdin1pxttmnpze5s0mwzeewnvddjejnxpeayy5uxsetvnsxe6serry5sxqnz6h64"  # Nobody here owns it.
CHAIN_DATA = ("blockchain", "blocks", "headers")


def together(node, other):
    node.wait(lambda: node.tip() == other.tip(), f"{node.name} at the block of {other.name}", 120)


def patient(node, *call):
    """The node answers "not yet" while its wallet catches up with a block."""
    value = []

    def answered():
        try:
            value[:] = [node.rpc(*call)]
            return True
        except RpcError:
            return False
    node.wait(answered, call[0], 60)
    return value[0]


def open_wallet(node):
    patient(node, "wallet.open", [node.wallet])
    if node.password:
        assert node.rpc("wallet.unlock", [node.password, 3600])["success"]
    node.refresh_wallet_binding()


def shown_private(node):
    private = {}
    for account in ACCOUNTS:
        view = node.rpc("wallet.orchard.getbalance", {"account": account})
        listed = node.rpc("wallet.orchard.listoperations", {"account": account})
        assert listed["account_sequence"] == listed["captured_source_sequence"], (account, listed["account_sequence"])
        private[account] = view["confirmed_una"], view["reserved_confirmed_una"]
    return private


def shown(node):
    """Private balances, public balance and every public coin and payment."""
    private = shown_private(node)
    coins = sorted((c["txid"], c["vout"], c["amount_una"], c["confirmations"], c["spendable"])
                   for c in node.rpc("wallet.listunspent"))
    return {"private": private, "public": node.rpc("wallet.getbalance")["total"], "coins": coins}


def comes_to(node, want, what, shown=shown):
    seen = []

    def same():
        try:
            seen[:] = [shown(node)]
        except (RpcError, KeyError, AssertionError) as error:
            seen[:] = [repr(error)]
        return seen[0] == want
    try:
        node.wait(same, what, 90)
    except RuntimeError as error:
        raise AssertionError((what, seen, want)) from error


def settled(node):
    now = []

    def steady():
        try:
            before, now[:] = now[:], [shown(node)]
        except (RpcError, KeyError, AssertionError):
            return False
        return now == before
    node.wait(steady, "a wallet at rest")
    return now[0]


def switch(owner, miner, block, *addresses):
    """`block`, the last one, is replaced by one block for each address."""
    together(miner, owner)
    miner.stop()
    owner.rpc("blockchain.invalidateblock", [block])
    for address in addresses:
        owner.mine(address)
    miner.start()
    together(miner, owner)


def rescan(owner, miner, public, old):
    def unchanged(what):
        had = settled(owner)
        done = owner.rpc("wallet.rescanblockchain", [0])
        assert done["success"] and done["scanned_blocks"] == owner.tip()[0] + 1, done
        comes_to(owner, had, f"the same wallet after a rescan {what}")
        print(f"PASS a rescan changes nothing {what}", flush=True)

    unchanged("with private payments in the chain")
    paid = {owner.rpc("wallet.sendtoaddress", [ELSEWHERE, 1.5])["txid"],
            owner.ready("shield", request(owner, 3, 5, [(old[3], 50000)]), check_restart=False)}
    unchanged("while two payments wait")
    assert paid <= set(owner.rpc("getblock", [owner.mine(ELSEWHERE), 1])["tx"])
    switch(owner, miner, owner.mine(public), ELSEWHERE, public)
    unchanged("after a change of the chain")
    had = settled(owner)
    owner.mine(public)
    together(miner, owner)
    assert round(settled(owner)["public"] - had["public"], 8) == 100
    print("PASS the wallet goes on after the rescan", flush=True)


def put_back(node, case):
    """The older files take the place of the newer ones."""
    older = node.root / "older"
    if case.startswith("gone"):
        for folder in CHAIN_DATA:
            shutil.rmtree(node.datadir / folder)
        return
    if case in ("only", "plain", "plain-v3"):
        for file in (node.datadir / "wallets").glob(f"wallet_{node.wallet}.db*"):
            file.unlink()
        for file in (older / "wallets").glob(f"wallet_{node.wallet}.db*"):
            shutil.copyfile(file, node.datadir / "wallets" / file.name)
        return
    for folder in older.iterdir():
        shutil.rmtree(node.datadir / folder.name)
        shutil.copytree(folder, node.datadir / folder.name)


def run(args, stack):
    def begin(node):
        print(node.name, node.root, flush=True)
        if not args.keep:
            stack.callback(shutil.rmtree, node.root)
        stack.callback(node.stop)
        node.start()
        return node

    miner = PeerNode(args.daemon, args.storage_migrator, "miner")
    owner = PeerNode(args.daemon, args.storage_migrator, "owner", [miner])
    begin(miner)
    owner.pow_profile = miner.pow_profile
    if args.case.startswith("plain"):
        owner.password = ""
    begin(owner)
    public, old, _ = prepare(owner, [(3, 400000), (17, 300000)])
    together(miner, owner)
    if args.case == "rescan":
        rescan(owner, miner, public, old)
        return
    owner.stop()
    early = args.case in ("before-v3", "plain-v3")
    if early:
        shutil.copytree(owner.datadir / "wallets", owner.root / "older" / "wallets")
    if args.case.endswith("v3"):
        upgrade_index(owner, args.index_upgrade)
        owner.start()  # The wallet's history moves into the new index first.
        together(owner, miner)
        open_wallet(owner)
        settled(owner)
        owner.stop()
    for folder in () if early or args.case.startswith("gone") else CHAIN_DATA if args.case.startswith("chain") else ("wallets",):
        shutil.copytree(owner.datadir / folder, owner.root / "older" / folder)
    owner.start()
    together(owner, miner)
    open_wallet(owner)
    settled(owner)

    paid = owner.ready("spend", request(owner, 3, 2, [(old[17], 150000)], []), check_restart=False)
    later = [patient(owner, "wallet.getnewaddress", [kind, "regtest"])["address"] for kind in
             (("taproot",) * 4 + ("p2mr",) if args.case.startswith("plain") else ("taproot", "p2mr") * 2)]
    if early:
        later += [patient(owner, "wallet.getnewaddress", ["taproot", "regtest"])["address"] for _ in range(20)]
    assert paid in owner.rpc("getblock", [owner.mine(later[1]), 1])["tx"]
    patient(owner, "wallet.sendtoaddress", [ELSEWHERE, 1.5])
    owner.mine(later[3])
    switch(owner, miner, owner.mine(public), later[0], later[2])
    for _ in range(2):
        owner.mine(ELSEWHERE)
    together(miner, owner)
    had = settled(owner)
    if args.case.startswith("gone"):
        before = had["public"]
        last = owner.mine(public)
        together(miner, owner)
        had = settled(owner)  # The coin of this block is not ripe, so only the total has it.
        assert round(had["public"] - before, 8) == 100
        had["public"] = before
    owner.stop()
    put_back(owner, args.case)
    if args.case.startswith("gone"):
        miner.rpc("blockchain.invalidateblock", [last])
        miner.mine(ELSEWHERE)
    owner.start()
    together(owner, miner)
    open_wallet(owner)
    if args.case == "gone-v3":
        for call in (["wallet.getbalance"], ["wallet.listunspent"], ["wallet.sendtoaddress", [ELSEWHERE, 1.5]]):
            try:
                raise AssertionError((call, owner.rpc(*call)))
            except RpcError as error:
                assert "--upgrade-wallet-index-v3" in error.rpc_message, (call, error.rpc_message)
        print("PASS the wallet says what the new folder needs", flush=True)
        comes_to(owner, had["private"], "the private coins, which need no upgrade", shown_private)
        print("PASS the private coins are there before", flush=True)
        owner.stop()
        shutil.rmtree(owner.root / "other")
        upgrade_index(owner, args.index_upgrade)
        owner.start()
        together(owner, miner)
        open_wallet(owner)
    comes_to(owner, had, "everything from after the copy")
    print("PASS everything from after the copy is there again", flush=True)

    for address in (later[4 if args.case.startswith("plain") else 3], later[0]):
        owner.mine(address)
        together(miner, owner)
        now = settled(owner)
        assert round(now["public"] - had["public"], 8) == 100 and now["private"] == had["private"], (now, had)
        had = now
    fresh = patient(owner, "wallet.getnewaddress", ["taproot", "regtest"])["address"]
    assert fresh not in (public, *later), "an address was given out twice"
    sent = patient(owner, "wallet.sendtoaddress", [ELSEWHERE, 130.0])["txid"]
    assert sent in owner.rpc("getblock", [owner.mine(ELSEWHERE), 1])["tx"]
    together(miner, owner)
    had = settled(owner)
    owner.stop()
    owner.start()
    together(owner, miner)
    open_wallet(owner)
    comes_to(owner, had, "the same wallet after a restart")
    print("PASS it receives on its addresses, gives out new ones and pays", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("index_upgrade", nargs="?", type=Path,
                        help="test_orchard_wallet_cycle_daemon, for its offline index upgrade")
    parser.add_argument("--case", choices=("file", "only", "plain", "chain", "gone", "file-v3", "before-v3", "plain-v3",
                                           "chain-v3", "gone-v3",
                                           "rescan"), required=True)
    parser.add_argument("--keep", action="store_true", help="keep the node folders")
    args = parser.parse_args()
    if args.case.endswith("v3") and not args.index_upgrade:
        parser.error(f"{args.case} needs index_upgrade")
    with ExitStack() as stack:
        run(args, stack)


if __name__ == "__main__":
    main()
