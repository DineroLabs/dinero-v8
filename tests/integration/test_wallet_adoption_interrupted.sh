#!/bin/bash
# Kills `dinerod --adopt-wallets` at random moments and checks that the result
# is always safe: the old folder is unchanged, a node refuses to start on an
# unfinished copy, and running the command again completes it with every
# wallet intact and every registry path inside the new folder.
# Usage: test_wallet_adoption_interrupted.sh <path to dinerod> [rounds]
set -u
D="$1"; ROUNDS="${2:-24}"
[ -x "$D" ] || { echo "FAIL: dinerod not found at $D"; exit 1; }
T="$(mktemp -d "${TMPDIR:-/tmp}/dinero-adopt-kill.XXXXXX")"
trap 'rm -rf "$T"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "$T/old/wallets" "$T/old/hd_wallet"
python3 - "$T/old" <<'PY' || fail "could not build the fixture"
import os, sqlite3, sys
old = sys.argv[1]
r = sqlite3.connect(old + "/wallet_registry.db"); r.execute("PRAGMA journal_mode=WAL")
r.execute("CREATE TABLE wallets(id INTEGER PRIMARY KEY,name TEXT NOT NULL UNIQUE,path TEXT NOT NULL UNIQUE,"
          "network TEXT NOT NULL DEFAULT 'mainnet',encrypted INTEGER NOT NULL DEFAULT 0,fingerprint BLOB,"
          "created_at INTEGER NOT NULL DEFAULT 0,last_opened INTEGER)")
for i in range(1, 7):                      # six wallets of 16 MiB each, so a copy takes long enough to interrupt
    name = "W%d" % i
    r.execute("INSERT INTO wallets(id,name,path) VALUES(?,?,?)", (i, name, old + "/wallets/wallet_" + name + ".db"))
    w = sqlite3.connect(old + "/wallets/wallet_" + name + ".db")
    w.execute("CREATE TABLE k(v BLOB)"); w.execute("INSERT INTO k VALUES(?)", (os.urandom(16 << 20),))
    w.commit(); w.close()
r.commit(); r.close()
open(old + "/hd_wallet/wallet_state.db", "wb").write(os.urandom(4096))
PY
fingerprint() {  # every file of the old folder except the node's lock file
    python3 - "$T/old" <<'PY'
import hashlib, os, sys
h = hashlib.sha256()
for root, _, files in sorted(os.walk(sys.argv[1])):
    for name in sorted(files):
        if name == "dinerod.lock": continue
        path = os.path.join(root, name)
        h.update(os.path.relpath(path, sys.argv[1]).encode()); h.update(open(path, "rb").read())
print(h.hexdigest())
PY
}
check_new() {  # the finished copy: six full wallets, the seed store, paths inside the new folder
    python3 - "$T/old" "$T/new" <<'PY'
import os, sqlite3, sys
old, new = sys.argv[1], sys.argv[2]
r = sqlite3.connect("file:" + new + "/wallet_registry.db?mode=ro", uri=True)
rows = r.execute("SELECT id,name,path FROM wallets ORDER BY id").fetchall()
assert [x[0] for x in rows] == [1, 2, 3, 4, 5, 6], rows
for _, name, path in rows:
    assert os.path.normpath(path) == os.path.normpath(os.path.join(new, "wallets", "wallet_" + name + ".db")), path
    w = sqlite3.connect("file:" + path + "?mode=ro", uri=True)
    assert w.execute("SELECT length(v) FROM k").fetchall() == [(16 << 20,)], name
    # The content, not only its size. The old file is read without touching it.
    source = sqlite3.connect("file:" + os.path.join(old, "wallets", "wallet_" + name + ".db") + "?mode=ro&immutable=1", uri=True)
    assert w.execute("SELECT v FROM k").fetchall() == source.execute("SELECT v FROM k").fetchall(), name
assert open(new + "/hd_wallet/wallet_state.db", "rb").read() == open(old + "/hd_wallet/wallet_state.db", "rb").read()
assert not os.path.exists(new + "/.wallet-adoption-staging")
assert "state=complete" in open(new + "/wallet_recovery_target_v1").read()
PY
}
BEFORE="$(fingerprint)"
# How long an uninterrupted copy takes on this machine: kills are spread over that time.
mkdir -p "$T/new/blockchain/chaindb"; : > "$T/new/blockchain/chaindb/CURRENT"
WINDOW="$(python3 - "$D" "$T" <<'PY'
import subprocess, sys, time
start = time.time()
subprocess.run([sys.argv[1], "--adopt-wallets", "--from", sys.argv[2] + "/old", "--datadir", sys.argv[2] + "/new"],
               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
print("%.3f" % max(0.02, time.time() - start))
PY
)"
check_new || fail "the uninterrupted copy is wrong"
during=0; after=0; before=0
for round in $(seq 1 "$ROUNDS"); do
    rm -rf "$T/new"; mkdir -p "$T/new/blockchain/chaindb"; : > "$T/new/blockchain/chaindb/CURRENT"   # an existing chain: only the wallets need room
    "$D" --adopt-wallets --from "$T/old" --datadir "$T/new" > "$T/out" 2>&1 &
    pid=$!
    python3 -c "import random,sys,time; time.sleep(random.uniform(0.0, float(sys.argv[1])))" "$WINDOW"
    kill -KILL "$pid" 2>/dev/null; wait "$pid" 2>/dev/null
    state="$(sed -n 's/^state=//p' "$T/new/wallet_recovery_target_v1" 2>/dev/null)"
    case "$state" in
        unfinished)
            during=$((during+1))
            "$D" --datadir "$T/new" --p2p.offline=1 > "$T/start" 2>&1 &
            node=$!
            for _ in $(seq 1 60); do kill -0 "$node" 2>/dev/null || break; sleep 1; done
            if kill -0 "$node" 2>/dev/null; then kill -KILL "$node"; fail "round $round: a node kept running on an unfinished copy"; fi
            grep -a -q '^\[FATAL\] This data folder holds an unfinished wallet copy' "$T/start" || fail "round $round: unfinished copy was not refused"
            ;;
        complete) after=$((after+1)) ;;
        *) before=$((before+1)) ;;
    esac
    result="$("$D" --adopt-wallets --from "$T/old" --datadir "$T/new" 2>/dev/null | sed -n '2p')"
    [ "$result" = "result=adopted" ] || [ "$result" = "result=already_adopted" ] || fail "round $round: second run gave '$result' (state at the kill: ${state:-none})"
    check_new || fail "round $round: finished copy is wrong (state at the kill: ${state:-none})"
    [ "$(fingerprint)" = "$BEFORE" ] || fail "round $round: the old folder changed"
done
# A run in which no kill landed during the copy has shown nothing.
[ "$during" -ge 1 ] || fail "no kill landed during the copy in $ROUNDS rounds (window ${WINDOW}s)"
echo "wallet adoption under kill: $ROUNDS rounds recovered (killed before the marker: $before, during the copy: $during, after it finished: $after)"
