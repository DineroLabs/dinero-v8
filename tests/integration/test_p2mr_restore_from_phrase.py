#!/usr/bin/env python3
"""P2MR coins come back with the recovery phrase alone.

P2MR keys are derived from the BIP39 seed (BIP32 m/88'/1448'/account'/change/
index, then HKDF into ML-DSA-65). The wallet's PQ master only seals those keys
at rest. A restored wallet used to get no master, so it could not issue,
see or spend P2MR addresses. Now a restored wallet with nothing sealed under
another master gets a master of its own, and a restore registers its first
20 P2MR addresses before the rescan.

Plain regtest dinerod, offline. For an unencrypted and an encrypted wallet:
  1. A wallet pays two of its own P2MR addresses (index 0 and 3).
  2. The phrase alone is restored as another wallet: its balance includes the
     P2MR coins, its P2MR address at index 3 is the original's, and it spends
     both coins.
Then:
  3. A wallet restored by an older release (no master, no P2MR address) gets
     a master the next time it is unlocked; the master stays the same across
     a restart; after a rescan it spends a P2MR coin sent to it earlier.
  4. A restored wallet whose P2MR store already holds keys sealed under
     another master gets no new master, and the store is left as it was; a
     master an older release wrapped with the passphrase is kept, never
     replaced.
  5. A phrase with a BIP39 passphrase restores its P2MR coins only with that
     passphrase; with a wrong one it is a different wallet.
  6. P2MR addresses past the first 20: the restore keeps looking until 20 in
     a row past the last one with history are unused (a moving gap limit),
     counting a coin that was received and later spent as history; for an
     encrypted wallet too. Each widening is a full rescan, so its step doubles
     (20, 40, 80, ...) and a long history takes few rescans. Past its limit
     of widenings (lowered for the test) a restore stops, says where, and is
     incomplete; a full rescan continues it. A restore whose wallet cannot
     be locked again tries once more, and says so if it still cannot.
     Twenty P2MR addresses at other indices do not stand in for the first 20.
  7. The lasting restore status (wallet.getwalletinfo restore_recovery): a
     complete restore reports "complete"; a restore without the rescan
     records nothing; a restore the node stopped during reports
     "interrupted"; an incomplete one reports its reason; a partial rescan
     finishes neither, a full rescan finishes both. Whether P2MR is
     unavailable is read from the wallet's master when reported, not from
     the record.

The phrase is never printed. Usage: test_p2mr_restore_from_phrase.py DINEROD
"""
import os
import sqlite3
import sys
import tempfile
from pathlib import Path

from test_wallet_name_letters import Node, expect

PASSWORD = "p2mr-restore-regtest"
UNA = 100_000_000
FEE = 10_000
EACH = 20 * UNA


def address_of(reply):
    return reply.get("address") if isinstance(reply, dict) else reply


def pq_una(balance):
    return balance.get("pq_balance_una") if isinstance(balance, dict) else None


class Run:
    def __init__(self, node):
        self.node = node
        self.miner = None
        self.failures = 0

    def check(self, label, ok, detail=""):
        print(f"{'PASS' if ok else 'FAIL'} {label}{'' if ok else ': ' + detail}", flush=True)
        if not ok:
            self.failures += 1

    def open(self, name, encrypted):
        self.node.call("wallet.open", {"name": name})
        if encrypted:
            self.node.call("wallet.unlock", [PASSWORD, 3600])

    def mature_coin(self):
        utxos = self.node.call("wallet.listunspent", [1])
        if isinstance(utxos, dict):
            utxos = utxos.get("utxos") or []
        mature = [u for u in utxos if u.get("is_mature", True) and u.get("spendable", True)]
        expect(mature, "no mature spendable coin")
        return max(mature, key=lambda u: int(u.get("amount_una") or 0))

    def own_coins(self):
        """Mines mature coins to the open wallet (a wallet only tracks what it
        receives while open, and P2MR coins it is to spend must come from its
        own transactions, so every origin funds itself)."""
        self.miner = address_of(self.node.call("wallet.getnewaddress", ["taproot", "mine"]))
        self.node.call("generatetoaddress", [101, self.miner], timeout=300)

    def p2mr(self, index):
        row = self.node.call("wallet.getnewp2mraddress", {"account": 0, "change": 0, "address_index": index,
                                                          "leaf_index": 0, "label": ""})
        return {"index": index, "address": row["address"], "spk": "5320" + row["merkle_root_hex"]}

    def fund(self, targets):
        """Pays EACH to every target from one mature coin of the open wallet; returns the txid."""
        coin = self.mature_coin()
        change = int(coin["amount_una"]) - len(targets) * EACH - FEE
        outputs = [{"scriptPubKey": t["spk"], "amount": EACH / UNA} for t in targets] + [{self.miner: change / UNA}]
        raw = self.node.call("wallet.createrawtransaction", [[{"txid": coin["txid"], "vout": coin["vout"]}], outputs])
        signed = self.node.call("wallet.signrawtransaction", [raw["hex"]])
        sent = self.node.call("sendrawtransaction", [signed["hex"]])
        self.node.call("generatetoaddress", [1, self.miner])
        return sent if isinstance(sent, str) else (sent.get("txid") or sent.get("result"))

    def spend(self, txid, vout):
        to = address_of(self.node.call("wallet.getnewaddress", ["taproot", "spend"]))
        raw = self.node.call("wallet.createrawtransaction", [[{"txid": txid, "vout": vout}], [{to: (EACH - FEE) / UNA}]])
        signed = self.node.call("wallet.signrawtransaction", [raw["hex"]])
        self.node.call("sendrawtransaction", [signed["hex"]])
        self.node.call("generatetoaddress", [1, self.miner])

    def try_spend(self, label, txid, vout):
        try:
            self.spend(txid, vout)
            self.check(label, True)
        except Exception as e:
            self.check(label, False, ascii(str(e))[:250])

    def create(self, name, encrypted, passphrase=""):
        params = {"name": name, "word_count": 12}
        if passphrase:
            params["passphrase"] = passphrase
        reply = self.node.call("wallet.createhd", params)
        phrase = reply.get("mnemonic") or ""
        expect(len(phrase.split()) == 12, "createhd did not return a 12-word phrase")
        self.node.call("wallet.open", {"name": name})
        if encrypted:
            self.node.call("wallet.encrypt", [PASSWORD])
            self.node.call("wallet.unlock", [PASSWORD, 3600])
        return phrase

    def restore(self, name, phrase, encrypted, passphrase="", rescan=True, unlock=True, recovered=20):
        params = {"name": name, "mnemonic": phrase, "rescan": rescan}
        if encrypted:
            params["password"] = PASSWORD
        if passphrase:
            params["passphrase"] = passphrase
        reply = self.node.call("wallet.restore", params)
        expect(reply.get("success") is not False and not reply.get("error"), f"restore {name} failed")
        if rescan:
            # The desktop wizard warns on any p2mr_error: a complete restore
            # must not carry one, and must report its whole P2MR window (at
            # least 20 past the highest P2MR index with history).
            expect("p2mr_error" not in reply, f"restore {name} reported p2mr_error: {reply.get('p2mr_error')}")
            expect(reply.get("p2mr_addresses_recovered") == recovered,
                   f"restore {name} recovered {reply.get('p2mr_addresses_recovered')} P2MR addresses, "
                   f"not {recovered}")
        if unlock:
            self.open(name, encrypted)
        return reply


def restore_state(node):
    recovery = node.call("wallet.getrestorestatus").get("restore_recovery")
    return recovery if isinstance(recovery, dict) else {}


def set_restore_record(node, name, value):
    db = sqlite3.connect(wallet_db(node, name))
    with db:
        db.execute("INSERT OR REPLACE INTO settings(key, value, updated_at) VALUES "
                   "('wallet_restore_recovery_v1', ?, strftime('%s','now'))", (value,))
    db.close()


def wallet_db(node, name):
    return node.datadir / "wallets" / f"wallet_{name}.db"


def recovered_master_row(node, name):
    db = sqlite3.connect(f"file:{wallet_db(node, name)}?mode=ro", uri=True)
    try:
        return db.execute("SELECT value FROM settings WHERE key='wallet_recovered_pq_master_v1'").fetchone()
    finally:
        db.close()


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    dinerod = str(Path(sys.argv[1]).resolve(strict=True))
    base = Path(tempfile.mkdtemp(prefix="dinero-p2mr-restore-"))
    node = Node(dinerod, base / "node")
    node.datadir.mkdir()
    run = Run(node)
    try:
        node.start()

        for encrypted in (False, True):
            mode = "encrypted" if encrypted else "unencrypted"
            origin, restored = f"Origin{mode}", f"Restored{mode}"
            phrase = run.create(origin, encrypted)
            run.own_coins()
            originals = [run.p2mr(0), run.p2mr(3)]
            txid = run.fund(originals)
            origin_pq = pq_una(node.call("wallet.getbalance"))

            reply = run.restore(restored, phrase, encrypted, recovered=40)  # history at index 3: window 20, then 40
            phrase = ""
            state = restore_state(node)
            run.check(f"[{mode}] the restore's lasting status is complete",
                      reply.get("restore_recovery") == "complete" and state.get("state") == "complete" and
                      state.get("route") == "rescan", f"reply {reply.get('restore_recovery')}, status {state}")
            run.check(f"[{mode}] wallet.getwalletinfo reports the same status",
                      node.call("wallet.getwalletinfo").get("restore_recovery") == state)
            restored_pq = pq_una(node.call("wallet.getbalance"))
            run.check(f"[{mode}] the restored wallet's balance includes the P2MR coins",
                      restored_pq == origin_pq == 2 * EACH, f"origin {origin_pq}, restored {restored_pq}")
            run.check(f"[{mode}] the restored wallet's P2MR address at index 3 is the original's",
                      run.p2mr(3)["address"] == originals[1]["address"])
            run.try_spend(f"[{mode}] the restored wallet spends the coin at P2MR index 0", txid, 0)
            run.try_spend(f"[{mode}] the restored wallet spends the coin at P2MR index 3", txid, 1)

        # 3 and 4: wallets restored by an older release, which issued no P2MR
        # master and so registered no P2MR address. Emulated by a restore
        # without the rescan (which is what registers P2MR addresses) and
        # removing the recovered master afterwards.
        phrase = run.create("Old", encrypted=True)
        run.own_coins()
        old_p2mr = run.p2mr(5)
        old_p2mr_8 = run.p2mr(8)["address"]
        old_txid = run.fund([old_p2mr])
        run.restore("OldRestored", phrase, encrypted=True, rescan=False)
        run.restore("OldWithStore", phrase, encrypted=True, rescan=False)
        run.p2mr(6)  # OldWithStore now has a key sealed under its current master
        # Unlocked once (by restore()), so its passphrase wrapper holds its
        # master; no P2MR key issued, so its store holds nothing.
        run.restore("OldWithWrapper", phrase, encrypted=True, rescan=False)
        phrase = ""
        run.open("Old", True)
        node.stop()
        for name, keep_wrapper in (("OldRestored", False), ("OldWithStore", False), ("OldWithWrapper", True)):
            db = sqlite3.connect(wallet_db(node, name))
            with db:
                db.execute("DELETE FROM settings WHERE key='wallet_recovered_pq_master_v1'")
                if not keep_wrapper:
                    db.execute("DELETE FROM settings WHERE key='v7_pq_master_key_encrypted'")
            db.close()
        store = node.datadir / "wallets" / "v7_p2mr_OldWithStore.sqlite"
        kept = store.read_bytes()
        node.start()

        run.open("OldRestored", True)
        try:
            run.check("a wallet restored by an older release gets a master once unlocked",
                      run.p2mr(5)["address"] == old_p2mr["address"])
        except Exception as e:
            run.check("a wallet restored by an older release gets a master once unlocked", False, ascii(str(e))[:200])
        sealed = recovered_master_row(node, "OldRestored")
        run.open("Old", True)
        node.stop()
        node.start()
        run.open("OldRestored", True)
        run.check("its master stays the same across a restart",
                  sealed is not None and recovered_master_row(node, "OldRestored") == sealed)
        node.call("wallet.rescanblockchain", [0], timeout=600)
        run.try_spend("after a rescan it spends a P2MR coin sent before it got the master", old_txid, 0)

        # Keys sealed under a master that is gone: no replacement is issued.
        # Unlock itself refuses such a wallet (its P2MR inventory cannot be
        # authenticated), as it did before; opened, it has no P2MR master.
        refused = False
        try:
            run.open("OldWithStore", True)
            try:
                run.p2mr(7)
            except RuntimeError as e:
                refused = "v7_master_key_not_loaded" in str(e)
        except RuntimeError as e:
            refused = "PQ inventory master unavailable" in str(e)
        run.check("a store sealed under another master gets no new master", refused)
        run.check("no master was recorded for it", recovered_master_row(node, "OldWithStore") is None)
        run.open("Old", True)
        run.check("that store is left as it was", store.read_bytes() == kept)

        # A master an older release wrapped with the passphrase (and nothing
        # sealed under it yet) is kept, never replaced: no recovered master is
        # issued, the wallet unlocks with the wrapped one, and P2MR works.
        try:
            run.open("OldWithWrapper", True)
            issued = run.p2mr(8)["address"]
            run.check("a wallet with a wrapped master keeps it (no new one is issued)",
                      recovered_master_row(node, "OldWithWrapper") is None and issued == old_p2mr_8)
        except Exception as e:
            run.check("a wallet with a wrapped master keeps it (no new one is issued)", False, ascii(str(e))[:200])
        run.open("Old", True)

        # The same refusal for an unencrypted wallet, where the store check is
        # the only guard (nothing later rolls the open back).
        phrase = run.create("PlainOld", encrypted=False)
        plain_old_p2mr = run.p2mr(4)["address"]
        run.restore("PlainRestored", phrase, encrypted=False, rescan=False)
        run.restore("PlainWithStore", phrase, encrypted=False, rescan=False)
        run.p2mr(6)
        run.restore("PlainWithLink", phrase, encrypted=False, rescan=False)
        # An encrypted restore leaves the wallet locked, with its P2MR master
        # already wrapped by the password (so no release can mint another).
        run.restore("LockedAfterRestore", phrase, encrypted=True, rescan=False, unlock=False)
        phrase = ""
        run.check("a restore without the rescan records no restore status",
                  "restore_recovery" not in node.call("wallet.getrestorestatus"))
        info = node.call("wallet.getinfo")
        db = sqlite3.connect(f"file:{wallet_db(node, 'LockedAfterRestore')}?mode=ro", uri=True)
        wrapped = db.execute("SELECT 1 FROM settings WHERE key='v7_pq_master_key_encrypted'").fetchone()
        db.close()
        run.check("an encrypted restore leaves the wallet locked with its P2MR master wrapped",
                  info.get("locked") is True and wrapped is not None, f"locked={info.get('locked')} wrapped={wrapped}")
        run.open("PlainOld", False)
        node.stop()
        for name in ("PlainRestored", "PlainWithStore", "PlainWithLink"):
            db = sqlite3.connect(wallet_db(node, name))
            with db:
                db.execute("DELETE FROM settings WHERE key='wallet_recovered_pq_master_v1'")
            db.close()
        # A store on a volume that is not mounted: a link to nowhere.
        link = node.datadir / "wallets" / "v7_p2mr_PlainWithLink.sqlite"
        for f in (node.datadir / "wallets").glob("v7_p2mr_PlainWithLink.sqlite*"):
            f.unlink()
        link.symlink_to(base / "unmounted-volume" / "v7_p2mr_PlainWithLink.sqlite")
        plain_store = node.datadir / "wallets" / "v7_p2mr_PlainWithStore.sqlite"
        plain_kept = plain_store.read_bytes()
        node.start()
        # An unencrypted wallet restored by an older release: opening it
        # writes nothing; its first P2MR address request issues its master.
        run.open("PlainRestored", False)
        run.check("[unencrypted] opening a wallet restored by an older release issues no master",
                  recovered_master_row(node, "PlainRestored") is None)
        try:
            run.check("[unencrypted] its first P2MR address request issues one, and the address is the original's",
                      run.p2mr(4)["address"] == plain_old_p2mr and recovered_master_row(node, "PlainRestored") is not None)
        except Exception as e:
            run.check("[unencrypted] its first P2MR address request issues one, and the address is the original's",
                      False, ascii(str(e))[:200])
        run.open("PlainWithStore", False)
        refused = False
        try:
            run.p2mr(7)
        except RuntimeError as e:
            refused = "v7_master_key_not_loaded" in str(e)
        run.check("[unencrypted] a store sealed under another master gets no new master",
                  refused and recovered_master_row(node, "PlainWithStore") is None)
        run.open("PlainWithLink", False)
        try:
            run.p2mr(7)
        except RuntimeError:
            pass
        run.check("a store that is a link to nowhere gets no new master",
                  recovered_master_row(node, "PlainWithLink") is None)
        run.open("PlainOld", False)
        run.check("[unencrypted] that store is left as it was", plain_store.read_bytes() == plain_kept)

        # 5: BIP39 passphrase.
        phrase = run.create("WithPassphrase", encrypted=False, passphrase="extra words")
        run.own_coins()
        pp_txid = run.fund([run.p2mr(0)])
        right = run.restore("PassphraseRight", phrase, encrypted=False, passphrase="extra words", recovered=40)
        run.check("with its passphrase the P2MR coin comes back", pq_una(node.call("wallet.getbalance")) == EACH)
        wrong = run.restore("PassphraseWrong", phrase, encrypted=False, passphrase="other words")
        phrase = ""
        run.check("with a wrong passphrase it is a different wallet, with no P2MR coin",
                  wrong.get("first_address") != right.get("first_address") and
                  pq_una(node.call("wallet.getbalance")) == 0)
        run.open("PassphraseRight", False)
        run.try_spend("the wallet restored with its passphrase spends the P2MR coin", pp_txid, 0)

        # 6: beyond the first 20. Index 10 holds a coin; index 25 received
        # one that was later spent; index 44 holds one. Only a window that
        # moves past 10, then past 25 (counting the spent coin), reaches 44.
        # (Past 20 unused in a row nothing is looked for: the wallet issues
        # P2MR addresses in order, so its history has no such gap.)
        phrase = run.create("Far", encrypted=False)
        run.own_coins()
        near, far_spent, far = run.p2mr(10), run.p2mr(25), run.p2mr(44)
        spent_txid = run.fund([far_spent])
        run.spend(spent_txid, 0)
        far_txid = run.fund([near, far])
        try:
            reply = run.restore("FarRestored", phrase, encrypted=False, recovered=80)
            run.check("the restore finds a coin at P2MR index 44, past a spent one at 25",
                      pq_una(node.call("wallet.getbalance")) == 2 * EACH and reply.get("restore_recovery") == "complete",
                      f"found {pq_una(node.call('wallet.getbalance'))}, {reply.get('restore_recovery')}")
            run.try_spend("the restored wallet spends that coin", far_txid, 1)
        except Exception as e:
            run.check("the restore finds a coin at P2MR index 44, past a spent one at 25", False, ascii(str(e))[:250])
        # The coin at 44 has been spent by now: still history, so the
        # encrypted restore's window reaches 80 too, and finds the one at 10.
        try:
            reply = run.restore("FarRestoredEncrypted", phrase, encrypted=True, recovered=80, unlock=False)
            # Unlocked only to register addresses, locked before each rescan
            # and again at the end: the restore leaves it locked.
            run.check("[encrypted] after widening, the restore leaves the wallet locked",
                      node.call("wallet.getinfo").get("locked") is True, str(node.call("wallet.getinfo").get("locked")))
            run.open("FarRestoredEncrypted", True)
            run.check("[encrypted] the restore finds it too",
                      pq_una(node.call("wallet.getbalance")) == EACH and reply.get("restore_recovery") == "complete",
                      f"found {pq_una(node.call('wallet.getbalance'))}, {reply.get('restore_recovery')}")
        except Exception as e:
            run.check("[encrypted] the restore finds it too", False, ascii(str(e))[:250])
        # Locking the wallet again can fail (regtest-only forced failures,
        # counted per node process). That encrypted restore locks three times:
        # after registering 0..19, then before each of its two widening
        # rescans. A failed lock before a rescan stops the widening, and the
        # final lock tries again: the wallet ends locked, the restore is
        # incomplete. If that fails too, the reply says the wallet was left
        # unlocked.
        for failures, name in (("2", "FarLockRetried"), ("2,3", "FarLeftUnlocked")):
            run.open("Far", False)
            node.stop()
            os.environ["DINERO_TEST_RESTORE_LOCK_FAILURES"] = failures
            try:
                node.start()
            finally:
                del os.environ["DINERO_TEST_RESTORE_LOCK_FAILURES"]
            reply = node.call("wallet.restore", {"name": name, "mnemonic": phrase, "rescan": True,
                                                 "password": PASSWORD}, timeout=1800)
            locked = node.call("wallet.getinfo").get("locked")
            if failures == "2":
                run.check("a failed lock during a restore is tried again: the wallet ends locked, the restore "
                          "incomplete, and no unlocked warning",
                          locked is True and "p2mr_error" in reply and "wallet_left_unlocked" not in reply and
                          restore_state(node).get("state") == "incomplete",
                          f"locked={locked} {reply.get('p2mr_error')} {reply.get('wallet_left_unlocked')} "
                          f"{restore_state(node)}")
            else:
                run.check("a restore that cannot lock the wallet again says so (wallet_left_unlocked)",
                          locked is False and reply.get("wallet_left_unlocked") is True and "p2mr_error" in reply,
                          f"locked={locked} {reply.get('p2mr_error')} {reply.get('wallet_left_unlocked')}")
                node.call("wallet.lock")
        run.open("Far", False)
        node.stop()
        node.start()
        phrase = ""

        # A long chain: coins 20 apart at 10, 30, ..., 230. Each widening is
        # a full rescan, so the step doubles (window 40, 80, 160, 320): the
        # restore follows the whole chain in 4 widenings. With a fixed step
        # of 20 it would need 12, past the limit of 10.
        phrase = run.create("Long", encrypted=False)
        run.own_coins()
        chain = [run.p2mr(index) for index in range(10, 231, 20)]
        coin = run.mature_coin()
        small = UNA // 10
        change = int(coin["amount_una"]) - len(chain) * small - FEE
        outputs = [{"scriptPubKey": t["spk"], "amount": small / UNA} for t in chain] + [{run.miner: change / UNA}]
        raw = node.call("wallet.createrawtransaction", [[{"txid": coin["txid"], "vout": coin["vout"]}], outputs])
        node.call("sendrawtransaction", [node.call("wallet.signrawtransaction", [raw["hex"]])["hex"]])
        node.call("generatetoaddress", [1, run.miner])
        reply = node.call("wallet.restore", {"name": "LongRestored", "mnemonic": phrase, "rescan": True}, timeout=1800)
        run.check("one restore follows a long P2MR chain, the step doubling",
                  reply.get("restore_recovery") == "complete" and reply.get("p2mr_addresses_recovered") == 320 and
                  "p2mr_error" not in reply and pq_una(node.call("wallet.getbalance")) == len(chain) * small,
                  f"{reply.get('restore_recovery')} {reply.get('p2mr_error')} {reply.get('p2mr_addresses_recovered')} "
                  f"{pq_una(node.call('wallet.getbalance'))}")
        # The limit on widenings (10; lowered to 2 here, regtest only): the
        # same chain stops at index 80, says so, and the restore is
        # incomplete. A later full rescan continues from 80 (its step starts
        # at 20 again) and finishes it.
        run.open("Long", False)
        node.stop()
        os.environ["DINERO_TEST_RESTORE_P2MR_MAX_WIDENINGS"] = "2"
        try:
            node.start()
        finally:
            del os.environ["DINERO_TEST_RESTORE_P2MR_MAX_WIDENINGS"]
        reply = node.call("wallet.restore", {"name": "LongCapped", "mnemonic": phrase, "rescan": True}, timeout=1800)
        phrase = ""
        state = restore_state(node)
        run.check("a restore past its limit of widenings stops, says where, and is incomplete",
                  reply.get("p2mr_addresses_recovered") == 80 and
                  "checked up to index 80" in str(reply.get("p2mr_error")) and state.get("state") == "incomplete",
                  f"{reply.get('p2mr_addresses_recovered')} {reply.get('p2mr_error')} {state}")
        run.open("Long", False)
        node.stop()
        node.start()
        run.open("LongCapped", False)
        rescan = node.call("wallet.rescanblockchain", [0], timeout=1800)
        run.check("a full rescan continues it and finishes the restore",
                  rescan.get("p2mr_addresses_recovered") == 400 and "p2mr_error" not in rescan and
                  restore_state(node).get("state") == "complete" and
                  pq_una(node.call("wallet.getbalance")) == len(chain) * small,
                  f"{rescan.get('p2mr_addresses_recovered')} {rescan.get('p2mr_error')} {restore_state(node)} "
                  f"{pq_una(node.call('wallet.getbalance'))}")

        # 7: the lasting restore status after the restore call.
        phrase = run.create("Status", encrypted=False)
        run.restore("StatusRestored", phrase, encrypted=False)
        phrase = ""
        run.open("Status", False)
        node.stop()
        set_restore_record(node, "StatusRestored", "v1|rescan|in_progress|1|")
        node.start()
        run.open("StatusRestored", False)
        state = restore_state(node)
        run.check("a restore the node stopped during is reported as interrupted",
                  state.get("state") == "interrupted" and "rescan" in state.get("detail", ""), str(state))
        node.call("wallet.rescanblockchain", [1], timeout=600)
        run.check("a partial rescan does not finish it", restore_state(node).get("state") == "interrupted",
                  str(restore_state(node)))
        rescan = node.call("wallet.rescanblockchain", [0], timeout=600)
        run.check("a full rescan finishes it", rescan.get("restore_recovery") == "complete" and
                  restore_state(node).get("state") == "complete", f"{rescan.get('restore_recovery')} {restore_state(node)}")
        run.open("Status", False)
        node.stop()
        set_restore_record(node, "StatusRestored", "v1|rescan|incomplete|1|the chain rescan failed: test reason")
        node.start()
        run.open("StatusRestored", False)
        state = restore_state(node)
        run.check("an incomplete restore reports its reason",
                  state.get("state") == "incomplete" and state.get("detail") == "the chain rescan failed: test reason",
                  str(state))
        node.call("wallet.rescanblockchain", [0], timeout=600)
        run.check("a full rescan finishes an incomplete restore", restore_state(node).get("state") == "complete",
                  str(restore_state(node)))
        # A restore whose P2MR look-ahead never ran (it failed, or the node
        # stopped first) holds no P2MR keys: the finishing rescan issues them.
        phrase = run.create("NoLook", encrypted=False)
        run.own_coins()
        nolook_txid = run.fund([run.p2mr(2)])
        run.restore("NoLookRestored", phrase, encrypted=False, rescan=False)
        phrase = ""
        run.open("NoLook", False)
        node.stop()
        set_restore_record(node, "NoLookRestored", "v1|rescan|incomplete|1|P2MR addresses were not recovered: x")
        node.start()
        run.open("NoLookRestored", False)
        rescan = node.call("wallet.rescanblockchain", [0], timeout=600)
        run.check("a full rescan issues the missing P2MR look-ahead and finishes the restore",
                  rescan.get("p2mr_addresses_recovered") == 40 and restore_state(node).get("state") == "complete",
                  f"{rescan.get('p2mr_addresses_recovered')} {rescan.get('p2mr_error')} {restore_state(node)}")
        run.try_spend("that wallet then spends its P2MR coin", nolook_txid, 0)

        # Twenty P2MR addresses at other indices (20..39) do not stand in for
        # the first 20: the finishing rescan still registers 0..19 and finds
        # the coin at index 2.
        phrase = run.create("Others", encrypted=False)
        run.own_coins()
        others_txid = run.fund([run.p2mr(2)])
        run.restore("OthersRestored", phrase, encrypted=False, rescan=False)
        phrase = ""
        for index in range(20, 40):
            run.p2mr(index)
        run.open("Others", False)
        node.stop()
        set_restore_record(node, "OthersRestored", "v1|rescan|incomplete|1|P2MR addresses were not recovered: x")
        node.start()
        run.open("OthersRestored", False)
        node.call("wallet.rescanblockchain", [0], timeout=600)
        run.check("twenty P2MR addresses at other indices do not skip the first 20",
                  pq_una(node.call("wallet.getbalance")) == EACH and restore_state(node).get("state") == "complete",
                  f"found {pq_una(node.call('wallet.getbalance'))}, {restore_state(node)}")
        run.try_spend("that wallet then spends its coin at index 2", others_txid, 0)

        # Whether P2MR is unavailable is read from the wallet's master now. A
        # record written "unavailable" on a wallet that has a master does not
        # say so, and a full rescan finishes it; a record written "available"
        # on a wallet whose P2MR store is sealed under another master (it has
        # none) says so, and a rescan cannot finish it.
        run.open("Status", False)
        node.stop()
        set_restore_record(node, "StatusRestored", "v1|rescan|incomplete|0|no master")
        set_restore_record(node, "PlainWithStore", "v1|rescan|incomplete|1|x")
        node.start()
        run.open("StatusRestored", False)
        state = restore_state(node)
        run.check("a wallet with a P2MR master is not reported unavailable, whatever its record says",
                  "p2mr_unavailable" not in state, str(state))
        node.call("wallet.rescanblockchain", [0], timeout=600)
        run.check("and a full rescan finishes its restore", restore_state(node).get("state") == "complete",
                  str(restore_state(node)))
        run.open("PlainWithStore", False)
        node.call("wallet.rescanblockchain", [0], timeout=600)
        state = restore_state(node)
        run.check("a wallet without a P2MR master is reported unavailable, and a rescan does not finish it",
                  state.get("p2mr_unavailable") is True and state.get("state") == "incomplete", str(state))
    except Exception as e:
        run.failures += 1
        import traceback
        print(f"FAIL setup: {type(e).__name__} {ascii(str(e))[:400]}", flush=True)
        traceback.print_exc()
    finally:
        node.stop()

    if run.failures:
        print(f"FAILED: {run.failures} P2MR restore check(s)", flush=True)
        return 1
    print("ALL P2MR RESTORE CHECKS PASSED", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
