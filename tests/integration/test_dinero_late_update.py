#!/usr/bin/env python3
"""Nodes and wallets that are updated too late for the switch to the Dinero pool.

MINER runs this version. LATE runs the old rules, keeps private coins from
before the switch and is updated in place only when MINER's chain is past it.

  before   LATE was switched off before the switch.
  refused  LATE kept running and was handed blocks of the new pool.
  branch   LATE mined on by the old rules, with a private payment, and has more
           work than the real chain when it is updated.
  pending  LATE has private payments that no block took.
  snapshot The same as branch, on a node that was started from a snapshot.
  light    The same on a node without a coin set, like the phone apps. Its
           wallet has the words of an old full node, whose branch it follows.
  long     The same as branch with more blocks than one undo step can hold.
  deep     The same as branch, and the open wallet followed that branch for longer
           than the 256 blocks it can take back one by one.
  settled  The same as deep, and the real chain is so far ahead that no block can
           take the old payments again by the time the wallet looks at them.
  ahead    The same as branch, and the miner starts again while LATE is further on.
  reindex  LATE builds its data again (--reindex) from the blocks on its disk:
           at the update, still on the old-rule branch, and after it has left.

--old-daemon is the previous release's program with this regtest schedule. By
default this version stands in for it with --regtest-old-shielded-rules.
"""
import argparse
from contextlib import ExitStack
from http.client import HTTPException
import os
from pathlib import Path
import shutil
import threading
import time

from test_dinero_migration_conservation import follow
from test_dinero_private_funding import FEE, FORK, info, migrate, operations, queue, request, request_id
from test_dinero_private_wallet import balance, made
from test_dinero_restored_wallet import recover
from test_dinero_unupgraded_miner import PeerNode
from test_orchard_daemon_wallet_cycle import RpcError

if not __debug__:
    raise RuntimeError("Regtest assertions require unoptimized Python")

COINS, SMALL = (400000, 300000), 90000
TOTAL = sum(COINS)


class LateNode(PeerNode):
    """The old rules first; after update() this version on the same folder."""
    form = []  # Of its snapshot.

    def __init__(self, daemon, migrator, old_daemon, miner, profile):
        super().__init__(old_daemon or daemon, migrator, "late", peers=[miner],
                         extra=profile + ([] if old_daemon else ["--regtest-old-shielded-rules"]))
        self.profile = profile
        self.daemon, self.miner, self.previous = daemon, miner, bool(old_daemon)
        self.snapshot = None

    def start(self, extra=()):
        if self.snapshot:
            extra = [*extra, "--assumeutxo_forward_connect=1", "--utreexo.checkpoint_interval=1",
                     f"--assumeutxo_snapshot={self.snapshot}"]
        if self.previous:  # One isolated network for both programs.
            os.environ.update(DINERO_TEST_SHARED_PROFILE=self.miner.pow_profile,
                              DINERO_TEST_AUTOMATIC_STORAGE_UPGRADE="1")
            if self.profile:
                os.environ["DINERO_TEST_CATALOG"] = "1"
        super().start(extra)

    def check_profile(self):
        if not self.previous and not self.snapshot:  # That one is busy with MINER's blocks.
            super().check_profile()

    def stop(self):
        if not self.previous or self.process is None:
            return super().stop()
        # The previous program's test entry point takes its orders from stdin.
        self.process.communicate(b"stop\n", timeout=60)
        assert self.process.returncode == 0, "the old program did not stop cleanly"
        self.process = None

    def update(self, extra=(), unlock=True):
        self.stop()
        self.binary, self.extra, self.previous = str(Path(self.daemon).resolve()), self.profile, False
        self.peers = [self.miner]
        self.start(extra)
        if unlock:
            self.open_wallet()

    def open_wallet(self):
        self.rpc("wallet.open", [self.wallet])
        assert self.rpc("wallet.unlock", [self.password, 3600])["success"]
        self.refresh_wallet_binding()


class LightNode(LateNode):
    """It keeps no coins, only what the blocks prove, and starts from a small snapshot."""
    form = ["compact"]

    def start(self, extra=()):
        super().start([*extra, "--utreexo-bridge=0", "--utreexo-stateless=1", "--sync-profile=ios_utreexo"])


def log(node):
    return (node.root / f"process-{node.starts}.log").read_text(errors="replace")


def peers(node):
    return node.rpc("getconnectioncount")


def same_chain(late, miner, seconds=120):
    late.wait(lambda: late.tip() == miner.tip(), f"the real chain ({late.tip()} instead of {miner.tip()})", seconds)


def create_wallet(node):
    words = []

    def created():
        try:
            answer = node.rpc("wallet.createhd", [node.wallet, 12, "", node.password])
            assert answer["success"]
            words.append(answer["mnemonic"])
            return True
        except RpcError as error:  # A node from a snapshot loads the private history first.
            assert "Retry after history sync" in error.rpc_message, error.rpc_message
            return False
    node.wait(created, "the wallet")
    assert node.rpc("wallet.unlock", [node.password, 3600])["success"]
    node.refresh_wallet_binding()
    return words[0]


def prepare(late, miner):
    """LATE owns old private coins, and both nodes share a block before the switch."""
    for node in (miner, late):
        create_wallet(node)
    mine = miner.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    public = late.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    miner.generate(2, public)  # Mined DIN can go into the pool after 100 blocks.
    miner.generate(99, mine)
    miner.mine(mine)
    late.wait(lambda: late.tip() == miner.tip(), "block 102 over the peer connection")
    old = {a: late.rpc("wallet.orchard.createaccount", {"account": a})["address"] for a in (3, 17)}
    assert all(a.startswith("rdinorch1") for a in old.values())
    late.ready("shield", request(late, 3, 1, [(old[3], v) for v in COINS] + [(old[17], SMALL)]), check_restart=False)
    late.mine(public)
    miner.wait(lambda: miner.tip() == late.tip(), "the old node's block at the miner")
    while miner.rpc("getblockcount") < FORK - 3:
        miner.mine(mine)
    late.wait(lambda: late.tip() == miner.tip(), "the last blocks before the switch")
    return mine, public, old


def start_from_snapshot(late, miner):
    create_wallet(miner)
    mine = miner.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    miner.generate(101, mine)
    while miner.rpc("getblockcount") < FORK - 14:
        miner.mine(mine)
    late.snapshot = miner.root / "base.snapshot"
    assert miner.rpc("blockchain.dumptxoutset", [str(late.snapshot), *late.form])["base_height"] == FORK - 14
    while miner.rpc("getblockcount") < FORK - 4:  # A node loads a snapshot only once it is buried.
        miner.mine(mine)
    shutil.copyfile(miner.datadir / "regtest-pow-profile", late.datadir / "regtest-pow-profile")
    shutil.copytree(miner.datadir / "headers", late.datadir / "headers")
    late.start()
    same_chain(late, miner)
    return mine


def pay_old_coins(miner, mine, payments):
    own = miner.rpc("wallet.orchard.createaccount", {"account": 3})["address"]
    miner.synced(3)
    miner.ready("shield", request(miner, 3, 1, payments), check_restart=False)
    miner.mine(mine)
    return own


def prepare_snapshot(late, miner):
    """The same, but LATE starts from a snapshot and MINER pays it the old coins."""
    mine = start_from_snapshot(late, miner)
    create_wallet(late)
    public = late.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    old = {a: late.rpc("wallet.orchard.createaccount", {"account": a})["address"] for a in (3, 17)}
    pay_old_coins(miner, mine, [(old[3], v) for v in COINS] + [(old[17], SMALL)])
    same_chain(late, miner)
    return mine, public, old


def cross(miner, mine, height):
    """The real chain takes a deposit into the new pool right at the switch."""
    miner.rpc("wallet.orchard.createaccount", {"account": 9})
    miner.synced(9)
    deposit = miner.ready("shield", request(miner, 9, 77, [(info(miner, 9)["address"], 123456)]), check_restart=False)
    first = miner.mine(mine)
    assert miner.rpc("getblockcount") == FORK and deposit in miner.rpc("getblock", [first, 1])["tx"]
    while miner.rpc("getblockcount") < height:
        miner.mine(mine)
    return first


def to_the_switch(late, miner, mine):
    """Mine up to the last common block. The updated node then lets the old one go."""
    assert peers(miner) == 1, "the old node was refused before the switch"
    while miner.rpc("getblockcount") < FORK - 1:
        assert peers(miner) == 1
        miner.mine(mine)
    if late.previous:
        miner.wait(lambda: peers(miner) == 0, "the old node to be let go at the switch", 60)
        assert "upgrade-required: dinero-shielded-v1" in log(miner), "no reason was given"
        print("PASS the updated node keeps an old one until the switch, then refuses it with the reason", flush=True)
    follow(late, miner, FORK - 1)


def everything_is_there(late, miner, mine, coins=TOTAL):
    """The old coins are complete, and one update makes all of them spendable."""
    assert balance(late, 3) == (coins, 0, coins, 0), balance(late, 3)
    assert balance(late, 17) == (SMALL, 0, SMALL, 0), balance(late, 17)
    fees = 0
    for account in (3, 17):
        txid, quote = migrate(late, account)
        fees += quote["fee_una"]
        miner.wait(lambda: txid in miner.rpc("getrawmempool"), "the update at the miner")
        assert "quote" not in info(late, account)
    miner.mine(mine)
    same_chain(late, miner)
    held = [balance(late, a) for a in (3, 17)]
    assert all(view[1:] == (0, 0, 0) for view in held) and sum(view[0] for view in held) == coins + SMALL - fees, held
    print("PASS every old private coin is there and spendable after one update", flush=True)


def before(late, miner):
    mine, _, _ = prepare(late, miner)
    late.stop()
    while miner.rpc("getblockcount") < FORK - 1:
        miner.mine(mine)
    cross(miner, mine, FORK + 15)
    late.update()
    same_chain(late, miner)
    everything_is_there(late, miner, mine)


def refused(late, miner):
    mine, _, _ = prepare(late, miner)
    to_the_switch(late, miner, mine)
    first = cross(miner, mine, FORK + 3)
    for height in range(FORK, FORK + 4):
        block = miner.rpc("getblock", [miner.rpc("getblockhash", [height]), 0])
        try:
            answer = late.rpc("submitblock", [block])
        except RpcError as error:
            answer = str(error)
        print(f"old node, block {height}: {str(answer)[:160]}", flush=True)
    assert late.rpc("getblockcount") == FORK - 1
    late.update()
    same_chain(late, miner)
    assert late.rpc("getblockhash", [FORK]) == first
    everything_is_there(late, miner, mine)


def branch(late, miner, start=prepare):
    mine, public, old = start(late, miner)
    to_the_switch(late, miner, mine)
    paid = late.ready("spend", request(late, 3, 2, [(old[17], 150000)], []), check_restart=False)
    lost = [late.mine(public) for _ in range(7)]
    assert paid in late.rpc("getblock", [lost[0], 1])["tx"]
    first = cross(miner, mine, FORK + 3)
    assert late.rpc("getblockcount") == FORK + 6 > miner.rpc("getblockcount")
    late.update()
    same_chain(late, miner)
    assert late.rpc("getblockhash", [FORK]) == first
    print("PASS an updated node leaves its own old-rule branch although that one has more work", flush=True)
    while miner.rpc("getblockcount") < FORK + 11:
        miner.mine(mine)
    same_chain(late, miner)
    everything_is_there(late, miner, mine)
    late.stop()
    late.start()
    same_chain(late, miner)


def pending(late, miner):
    mine, _, old = prepare(late, miner)
    to_the_switch(late, miner, mine)
    sent = late.ready("spend", request(late, 3, 2, [(old[17], 150000)], []), check_restart=False)
    assert late.rpc("getrawmempool") == [sent]
    queue(late, "spend", 17, 3, [(old[3], 20000)], [])
    cross(miner, mine, FORK + 11)
    late.update()
    same_chain(late, miner)
    assert late.rpc("getrawmempool") == []
    assert list(operations(late, 3)) == [request_id(1)] and not operations(late, 17)
    gone = [[(entry["operation_id"], entry["txid"]) for entry in late.synced(a)["expired"]] for a in (3, 17)]
    assert gone == [[(request_id(2), sent)], [(request_id(3), None)]], gone
    assert not made(late, 3) and not made(late, 17)
    everything_is_there(late, miner, mine)


def snapshot(late, miner):
    branch(late, miner, prepare_snapshot)


def light(phone, miner):
    old = phone.peers[0]  # It has the same words, and it can mine.
    words = create_wallet(old)
    mine = start_from_snapshot(phone, miner)
    public = old.rpc("wallet.getnewaddress", ["taproot", "regtest"])["address"]
    own = old.rpc("wallet.orchard.createaccount", {"account": 0})["address"]
    away = pay_old_coins(miner, mine, [(own, v) for v in COINS])
    same_chain(phone, miner)
    assert phone.rpc("wallet.restore", {"name": phone.wallet, "mnemonic": words, "rescan": False})["success"]
    assert phone.rpc("wallet.encrypt", [phone.password])["success"]
    assert phone.rpc("wallet.unlock", [phone.password, 3600])["success"]
    phone.refresh_wallet_binding()
    recover(phone)
    to_the_switch(old, miner, mine)
    same_chain(phone, miner)
    lost = []
    for number, blocks in ((2, 6), (3, 1)):  # The start-up checks read the last block again.
        old.synced(0)
        paid = old.ready("spend", request(old, 0, number, [(away, 50000)], []), check_restart=False)
        lost += [old.mine(public) for _ in range(blocks)]
        assert paid in old.rpc("getblock", [lost[-blocks], 1])["tx"]
    same_chain(phone, old)
    first = cross(miner, mine, FORK + 3)
    old.stop()
    phone.update()
    same_chain(phone, miner)
    assert phone.rpc("getblockhash", [FORK]) == first
    recover(phone)
    assert balance(phone, 0) == (TOTAL, 0, TOTAL, 0), balance(phone, 0)
    print("PASS an updated light node leaves the old-rule branch and has every old coin back", flush=True)
    txid, quote = migrate(phone, 0)
    miner.wait(lambda: txid in miner.rpc("getrawmempool"), "the update at the miner")
    miner.mine(mine)
    same_chain(phone, miner)
    recover(phone)
    assert balance(phone, 0) == (TOTAL - quote["fee_una"], 0, 0, 0), balance(phone, 0)
    assert "SAFE MODE ACTIVATED" not in log(phone)
    phone.stop()
    phone.start()
    miner.mine(mine)
    same_chain(phone, miner)


def long(late, miner):
    mine, public, old = prepare(late, miner)
    to_the_switch(late, miner, mine)
    paid = late.ready("spend", request(late, 3, 2, [(old[17], 150000)], []), check_restart=False)
    first = late.mine(public)
    assert paid in late.rpc("getblock", [first, 1])["tx"]
    real = cross(miner, mine, FORK + 3)
    while late.rpc("getblockcount") < FORK + 2099:
        late.generate(min(100, FORK + 2099 - late.rpc("getblockcount")), public)
    late.start_seconds = late.rpc_timeout = 900  # A slow computer needs minutes for each step.
    late.update(unlock=False)
    assert log(late).count("[InvalidateBlock] Invalidating block") == 3, "it was not undone in parts"
    # The answer to unlock comes when the wallet has undone these blocks too.
    # A stop meanwhile must still end the daemon normally.
    late.rpc("wallet.open", [late.wallet])

    def unlock():
        try:
            late.raw("wallet.unlock", [late.password, 3600])
        except (OSError, HTTPException):
            pass  # The daemon ended first.
    waiting = threading.Thread(target=unlock)
    waiting.start()
    time.sleep(5)
    assert waiting.is_alive(), "the wallet was done too early for this check"
    late.stop()
    waiting.join()
    late.start()
    late.open_wallet()
    same_chain(late, miner)
    assert late.rpc("getblockhash", [FORK]) == real
    everything_is_there(late, miner, mine)


def deep(late, miner, settled=False):
    late.rpc_timeout = 300  # A call right after the update waits until 340 blocks are undone.
    # Now and then the wallet proves all of its saved states again, here 160 at once.
    late.catch_up_seconds = 300
    mine, public, old = prepare(late, miner)
    to_the_switch(late, miner, mine)
    # The wallet puts finished payments away eight or more at a time.
    numbers = range(2, 10 if settled else 4)
    gone = []
    for n in numbers:
        gone.append(late.ready("spend", request(late, 3, n, [(old[17], 150000)], []), check_restart=False) if n == 2 else
                    late.ready("shield", request(late, 3, n, [(old[3], 50000)]), check_restart=False))
        if settled or n == numbers[-1]:
            block = late.rpc("getblock", [late.mine(public), 1])
            assert set(gone[-1:] if settled else gone) <= set(block["tx"])
            late.synced(3)
    cross(miner, mine, FORK + (99 if settled else 3))
    while late.rpc("getblockcount") < FORK + 339:
        late.generate(20, public)
        late.synced(3)
    late.update(unlock=not settled)
    same_chain(late, miner)
    if settled:  # The wallet reads the whole switch at once, not block by block.
        late.open_wallet()
    # Both payments were settled long ago on that branch, and no block can take
    # them again. They must not come back with every block and hold coins.
    if not settled:  # The update of the coins uses the ones of the first, which ends it.
        everything_is_there(late, miner, mine)
        while miner.rpc("getblockcount") < FORK + 12:
            miner.mine(mine)
        same_chain(late, miner)
    for _ in range(2):
        shown = late.synced(3)
        expired = [(entry["operation_id"], entry["txid"]) for entry in shown["expired"]]
        assert expired == [(request_id(n), txid) for n, txid in zip(numbers, gone) if settled or n == 3], shown
        ends = {entry["operation_id"]: (entry["chain_observation"] or {}).get("outcome") for entry in shown["operations"]}
        assert ends == {request_id(1): "confirmed", **({} if settled else {request_id(2): "conflicted"})}, shown
        miner.mine(mine)
        same_chain(late, miner)
    if settled:
        everything_is_there(late, miner, mine)
    print("PASS old payments that lost their block hold no coins, and are shown as expired", flush=True)


def mines(node, address):
    try:
        node.mine(address)
    except RpcError:
        return False
    return True


def ahead(late, miner):
    """The updated miner works on while the late node follows a longer branch of its own."""
    mine, public, old = prepare(late, miner)
    to_the_switch(late, miner, mine)
    paid = late.ready("spend", request(late, 3, 2, [(old[17], 150000)], []), check_restart=False)
    assert paid in late.rpc("getblock", [late.mine(public), 1])["tx"]
    cross(miner, mine, FORK + 3)
    while late.rpc("getblockcount") < FORK + 40:
        late.generate(4, public)
        late.synced(3)
    # The checks before mining as they are on mainnet.
    with miner.config.open("a") as config:
        config.write("".join(f"mining.readiness.{line}\n" for line in (
            "allow_isolated=false", "require_fresh_tip=true", "require_header_convergence=true",
            "require_recent_peer_activity=true", "min_peers=1", "max_tip_lag=10")))
    for _ in range(2):  # Also when that node is the only one it hears from after a start.
        miner.stop()
        miner.start()
        late.stop()
        late.start()
        miner.wait(lambda: peers(miner) == 1, "the node with the longer branch")
        time.sleep(5)
        height = miner.rpc("getblockcount")
        # The peer has a minute to show the blocks it reports.
        miner.wait(lambda: mines(miner, mine), "a block while a peer reports more")
        for _ in range(2):
            miner.mine(mine)
        assert miner.rpc("getblockcount") == height + 3
        assert not miner.rpc("getblockchaininfo")["initialblockdownload"]
        assert late.rpc("getblockcount") == FORK + 40
    print("PASS the miner goes on while a peer is 40 blocks ahead on a branch it refused", flush=True)
    late.update()
    same_chain(late, miner)
    everything_is_there(late, miner, mine)


def reindex(late, miner):
    mine, public, old = prepare(late, miner)
    to_the_switch(late, miner, mine)
    for number, blocks in ((2, 3), (3, 1)):
        paid = late.ready("spend", request(late, 3, number, [(old[17], 50000)], []), check_restart=False)
        assert paid in late.rpc("getblock", [late.mine(public), 1])["tx"]
        for _ in range(blocks - 1):
            late.mine(public)
        late.synced(3)
    real = cross(miner, mine, FORK + 2)
    for start in (late.update, late.start):
        late.stop()
        start(["--reindex"])
        same_chain(late, miner)
        assert late.rpc("getblockhash", [FORK]) == real
        assert "Reindex failed" not in log(late)
        print("PASS a node that followed an old-rule branch can build its data again", flush=True)
    late.open_wallet()
    while miner.rpc("getblockcount") < FORK + 11:
        miner.mine(mine)
    same_chain(late, miner)
    everything_is_there(late, miner, mine)


CASES = {"before": before, "refused": refused, "branch": branch, "pending": pending, "snapshot": snapshot,
         "light": light, "long": long, "deep": deep,
         "settled": lambda late, miner: deep(late, miner, settled=True), "ahead": ahead, "reindex": reindex}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("daemon")
    parser.add_argument("storage_migrator")
    parser.add_argument("--old-daemon")
    parser.add_argument("--case", choices=CASES, action="append")
    parser.add_argument("--keep", action="store_true", help="keep the node folders")
    args = parser.parse_args()
    for case in args.case or CASES:
        with ExitStack() as stack:
            # Only this profile has snapshots with the private pool in them.
            profile = ["--dinero-light-regtest"] if case in ("snapshot", "light") else []
            miner = PeerNode(args.daemon, args.storage_migrator, "miner", extra=profile)
            late = LateNode(args.daemon, args.storage_migrator, args.old_daemon, miner, profile)
            nodes = [miner, late]
            if case == "light":
                late = LightNode(args.daemon, args.storage_migrator, args.old_daemon, miner, profile)
                late.peers = [nodes[1]]
                nodes.append(late)
            for node in nodes:
                print(node.name, node.root, flush=True)
                if not args.keep:
                    stack.callback(shutil.rmtree, node.root)
                stack.callback(node.stop)
                if node is not late or not profile:
                    node.start()
            began = time.monotonic()
            CASES[case](late, miner)
            print(f"PASS {case} in {time.monotonic() - began:.0f} s", flush=True)


if __name__ == "__main__":
    main()
