#!/bin/bash
# A wallet recovery folder, driven through the real dinerod binary:
# adoption, the start-up refusals, and the first-start conversion to wallet
# index v3. Usage: test_wallet_recovery_folder_startup.sh <path to dinerod>
# [orchard|no-orchard]   (how that dinerod was built; default orchard)
# Exits non-zero on the first failed check.
set -u
D="$1"
[ -x "$D" ] || { echo "FAIL: dinerod not found at $D"; exit 1; }
BACKEND="${2:-orchard}"
T="$(mktemp -d "${TMPDIR:-/tmp}/dinero-recovery-startup.XXXXXX")"
NODE_PID=""
cleanup() { [ -n "$NODE_PID" ] && kill -KILL "$NODE_PID" 2>/dev/null; rm -rf "$T"; }
trap cleanup EXIT
fail() { echo "FAIL: $*"; exit 1; }
checks=0
ok() { checks=$((checks+1)); }
# Ports nobody else in a parallel test run is likely to hold; the node is offline.
RPC=$((20000 + RANDOM % 20000)); P2P=$((RPC + 1))
RUN="--rpc --rpcport $RPC --p2pport $P2P --p2p.offline=1 --portmap=0 --lightning.oracles.enable=0"

make_old() {  # an old data folder with one wallet
    mkdir -p "$1/wallets"
    python3 - "$1" <<'PY' || fail "could not build the fixture"
import sqlite3, sys
old = sys.argv[1]
r = sqlite3.connect(old + "/wallet_registry.db")
r.execute("CREATE TABLE wallets(id INTEGER PRIMARY KEY,name TEXT NOT NULL UNIQUE,path TEXT NOT NULL UNIQUE,"
          "network TEXT NOT NULL DEFAULT 'mainnet',encrypted INTEGER NOT NULL DEFAULT 0,fingerprint BLOB,"
          "created_at INTEGER NOT NULL DEFAULT 0,last_opened INTEGER)")
r.execute("INSERT INTO wallets(id,name,path) VALUES(9,'Carried',?)", (old + "/wallets/wallet_Carried.db",))
w = sqlite3.connect(old + "/wallets/wallet_Carried.db")
w.execute("CREATE TABLE k(v)"); w.commit(); w.close(); r.commit(); r.close()
PY
}
adopt_into() {  # $1 old, $2 new. The chain-size requirement cannot be met on a
    # test machine, so the folder briefly looks like it already has a chain.
    mkdir -p "$2/blockchain/chaindb"; : > "$2/blockchain/chaindb/CURRENT"
    "$D" --adopt-wallets --from "$1" --datadir "$2" > "$T/adopt.out" 2>&1 || { cat "$T/adopt.out"; fail "adopt refused"; }
    grep -q '^result=adopted$' "$T/adopt.out" || fail "adopt did not report adopted"
    rm "$2/blockchain/chaindb/CURRENT" && rmdir "$2/blockchain/chaindb" "$2/blockchain" || fail "fixture chain folder not empty"
}
start_and_stop() {  # $1 datadir, $2 log; waits until the node says it is running
    "$D" --datadir "$1" $RUN > "$2" 2>&1 &
    NODE_PID=$!
    for _ in $(seq 1 180); do
        grep -a -q "Dinero daemon is running" "$2" && break
        kill -0 "$NODE_PID" 2>/dev/null || break
        sleep 1
    done
    grep -a -q "Dinero daemon is running" "$2" || {
        # Enough to tell a refusal from a slow or stuck start afterwards.
        grep -a -n '^\[FATAL\]\|\[WalletRecovery\]\|Fresh store\|Failed to start\|All services started' "$2" | tail -20
        tail -20 "$2"; fail "node did not start in $1"; }
    if [ -n "${WHILE_RUNNING:-}" ]; then eval "$WHILE_RUNNING"; fi
    kill -INT "$NODE_PID"
    for _ in $(seq 1 90); do kill -0 "$NODE_PID" 2>/dev/null || break; sleep 1; done
    kill -0 "$NODE_PID" 2>/dev/null && fail "node did not stop"
    NODE_PID=""
}
must_exit() {  # $1 datadir, $2 log, rest: extra arguments. A node that has to
    # refuse exits by itself within seconds; one that keeps running is a failure.
    local dir="$1" log="$2"; shift 2
    "$D" --datadir "$dir" "$@" $RUN > "$log" 2>&1 &
    NODE_PID=$!
    for _ in $(seq 1 60); do kill -0 "$NODE_PID" 2>/dev/null || break; sleep 1; done
    if kill -0 "$NODE_PID" 2>/dev/null; then
        kill -KILL "$NODE_PID"; wait "$NODE_PID" 2>/dev/null; NODE_PID=""
        fail "node kept running in $dir although it had to refuse"
    fi
    wait "$NODE_PID"; local status=$?; NODE_PID=""
    return $status
}
expect_refusal() {  # $1 log, $2 text that must be on the single [FATAL] line
    [ "$(grep -a -c '^\[FATAL\] ' "$1")" -ge 1 ] || { tail -5 "$1"; fail "no [FATAL] line"; }
    grep -a '^\[FATAL\] ' "$1" | head -1 | grep -q "$2" || { grep -a '^\[FATAL\] ' "$1"; fail "refusal does not say: $2"; }
    grep -a -q "Dinero daemon is running" "$1" && fail "node started although it had to refuse"
    ok
}

make_old "$T/old"

# 0. A new folder inside the old one is refused before any lock file is made
#    there: nothing may appear in the old folder, not even from the read-only
#    status command.
for inside in "$T/old/wallets" "$T/old/recovery"; do
    for mode in --adopt-wallets-status --adopt-wallets; do
        "$D" $mode --from "$T/old" --datadir "$inside" > "$T/inside.out" 2>&1
        grep -q '^reason=target_inside_source$' "$T/inside.out" || { cat "$T/inside.out"; fail "$mode into $inside not refused as inside the old folder"; }; ok
    done
done
[ "$(ls -A "$T/old/wallets")" = "wallet_Carried.db" ] || fail "something was created in the old wallets folder"; ok
#    A ".." in either path is refused: after a link it names two places.
mkdir "$T/links"; ln -s "$T/old/wallets" "$T/links/w"
for mode in --adopt-wallets-status --adopt-wallets; do
    "$D" $mode --from "$T/old" --datadir "$T/links/w/../new2" > "$T/dots.out" 2>&1
    grep -q '^reason=bad_arguments$' "$T/dots.out" || { cat "$T/dots.out"; fail "$mode with .. in the new folder's path not refused"; }; ok
    "$D" $mode --from "$T/old/wallets/.." --datadir "$T/dots-new" > "$T/dots.out" 2>&1
    grep -q '^reason=bad_arguments$' "$T/dots.out" || { cat "$T/dots.out"; fail "$mode with .. in the old folder's path not refused"; }; ok
done
[ ! -e "$T/old/new2" ] && [ ! -e "$T/links/new2" ] && [ ! -e "$T/dots-new" ] || fail "a folder was created for a refused path"; ok
rm -rf "$T/links"
#    An old folder that cannot be written (a read-only disk, a backup) cannot
#    take the lock file, and no node can be running in it. It is copied, not
#    reported as in use.
cp -R "$T/old" "$T/readonly"; rm -f "$T/readonly/dinerod.lock" "$T/readonly/dinerod.pid"
python3 - "$T/readonly" <<'PY' || fail "could not point the read-only fixture at itself"
import sqlite3, sys
r = sqlite3.connect(sys.argv[1] + "/wallet_registry.db")
r.execute("UPDATE wallets SET path=?", (sys.argv[1] + "/wallets/wallet_Carried.db",)); r.commit(); r.close()
PY
chmod -R a-w "$T/readonly"
if [ "$(id -u)" -ne 0 ]; then
    "$D" --adopt-wallets-status --from "$T/readonly" --datadir "$T/from-readonly" > "$T/ro.out" 2>&1
    grep -q '^result=ready$' "$T/ro.out" || { cat "$T/ro.out"; chmod -R u+w "$T/readonly"; fail "a read-only old folder was not accepted"; }; ok
    [ "$(ls -A "$T/readonly" | sort | tr '\n' ' ')" = "wallet_registry.db wallets " ] || { chmod -R u+w "$T/readonly"; fail "something was created in a read-only old folder"; }; ok
fi
chmod -R u+w "$T/readonly"
[ ! -e "$T/old/recovery" ] || fail "a folder was created inside the old folder"; ok

# 1. An unfinished copy: the node must not start there.
adopt_into "$T/old" "$T/unfinished"
sed 's/^state=complete$/state=unfinished/' "$T/unfinished/wallet_recovery_target_v1" > "$T/m" && mv "$T/m" "$T/unfinished/wallet_recovery_target_v1"
must_exit "$T/unfinished" "$T/unfinished.log"
[ $? -ne 0 ] || fail "unfinished folder: exit status 0"; ok
expect_refusal "$T/unfinished.log" "unfinished wallet copy"
[ ! -e "$T/unfinished/blockchain" ] || fail "unfinished folder: a chain was created"; ok

# 2. A snapshot on the command line is refused, and nothing is created.
adopt_into "$T/old" "$T/arg"
must_exit "$T/arg" "$T/arg.log" --assumeutxo_snapshot="$T/none.dat"
[ $? -ne 0 ] || fail "snapshot argument: exit status 0"; ok
# Refused by the command-line rule itself, before any configuration is read:
# its message names the option.
expect_refusal "$T/arg.log" "cannot start from a snapshot (--assumeutxo_snapshot)"
[ ! -e "$T/arg/blockchain" ] || fail "snapshot argument: a chain was created"; ok

# 3. The same from the folder's configuration file.
adopt_into "$T/old" "$T/conf"
printf 'assumeutxo_snapshot=%s\n' "$T/none.dat" > "$T/conf/dinero.conf"
must_exit "$T/conf" "$T/conf.log"
[ $? -ne 0 ] || fail "snapshot in configuration: exit status 0"; ok
expect_refusal "$T/conf.log" "snapshot settings found in its configuration"
# The node must not get as far as looking for the snapshot.
grep -a -q "ignoring unreadable candidate" "$T/conf.log" && fail "snapshot in configuration: the node went on to look for the snapshot"; ok
# The refusal came before anything was loaded: with the setting removed the
# same folder starts, converts and is not a snapshot folder.
rm "$T/conf/dinero.conf"
if [ "$BACKEND" = "no-orchard" ]; then
    # A build without private payments cannot follow the chain past their
    # activation: it must refuse a recovery folder outright, in one line.
    must_exit "$T/conf" "$T/conf2.log"
    [ $? -ne 0 ] || fail "build without private payments: exit status 0"; ok
    expect_refusal "$T/conf2.log" "this build has no private payments support"
    [ ! -e "$T/conf/blockchain/utxo" ] || fail "build without private payments: wallet index created"; ok
    echo "PASS: $checks checks (build without private payments: refusal only)"
    exit 0
fi
start_and_stop "$T/conf" "$T/conf2.log"
grep -a -q "Wallet index v3 full-archive metadata-only route" "$T/conf2.log" || fail "folder unusable after a refused snapshot setting"; ok
"$D" --legacy-snapshot-status --datadir "$T/conf" 2>/dev/null | grep -q '^legacy_snapshot_status=current_or_full$' || fail "folder looks snapshot-started after a refused snapshot setting"; ok
"$D" --wallet-index-v3-status --datadir "$T/conf" 2>/dev/null | grep -q '^wallet_index_v3_status=ready$' || fail "folder not v3 after a refused snapshot setting"; ok

# 4. First start converts to wallet index v3 and runs; the wallet is there.
adopt_into "$T/old" "$T/good"
start_and_stop "$T/good" "$T/good1.log"
# The chain store is put on the layout Orchard needs BEFORE the index is
# converted: a v3 start never does it, and without it the node stops one
# block before Orchard activation (seen on a full sync from the first block).
grep -a -q '^\[WalletRecovery\] Chain storage for private payments: upgraded' "$T/good1.log" || fail "first start did not upgrade the chain storage layout"; ok
[ "$(grep -a -n 'Chain storage for private payments: upgraded' "$T/good1.log" | head -1 | cut -d: -f1)" -lt "$(grep -a -n '\[WalletRecovery\] Preparing' "$T/good1.log" | head -1 | cut -d: -f1)" ] || fail "storage layout was upgraded after the index conversion"; ok
[ -d "$T/good/blockchain/chaindb.legacy-v1" ] || fail "no rollback copy of the legacy chain store"; ok
[ "$(grep -a -c '\[WalletRecovery\] Preparing' "$T/good1.log")" -eq 1 ] || fail "first start did not convert exactly once"; ok
grep -a -q "Wallet index v3 offline upgrade verified" "$T/good1.log" || fail "conversion was not verified"; ok
grep -a -q "Wallet index v3 full-archive metadata-only route" "$T/good1.log" || fail "node did not run the v3 route"; ok
"$D" --wallet-index-v3-status --datadir "$T/good" 2>/dev/null | grep -q '^wallet_index_v3_status=ready$' || fail "folder is not v3 after its first start"; ok
[ -f "$T/good/wallets/wallet_Carried.db" ] || fail "adopted wallet file is gone"; ok
# 5. A second start does not convert again.
start_and_stop "$T/good" "$T/good2.log"
[ "$(grep -a -c '\[WalletRecovery\] Preparing' "$T/good2.log")" -eq 0 ] || fail "second start converted again"; ok
grep -a -q '^\[WalletRecovery\] Chain storage for private payments: no change (already separated)' "$T/good2.log" || fail "second start did not find the storage already upgraded"; ok
grep -a -q "Wallet index v3 full-archive metadata-only route" "$T/good2.log" || fail "second start left the v3 route"; ok

# 6. An ordinary new folder is left alone.
mkdir "$T/plain"
start_and_stop "$T/plain" "$T/plain.log"
[ "$(grep -a -c '\[WalletRecovery\]' "$T/plain.log")" -eq 0 ] || fail "ordinary folder was treated as a recovery folder"; ok
"$D" --wallet-index-v3-status --datadir "$T/plain" 2>/dev/null | grep -q '^wallet_index_v3_status=upgrade_available$' || fail "ordinary folder was converted"; ok

# 7. Wallets adopted into a folder that already has a chain on the v2 index
#    (not a fresh folder): the next start converts it and runs the v3 route.
#    A started folder has its own default wallet and seed, so adoption
#    refuses it as it stands; the chain is what gets reused.
"$D" --adopt-wallets-status --from "$T/old" --datadir "$T/plain" 2>/dev/null | grep -q '^reason=target_has_wallets$' || fail "a folder with its own wallet was not refused"; ok
strip_wallets() { rm -rf "$1/wallets" "$1/hd_wallet"; rm -f "$1"/wallet_registry.db* "$1/wallet.log"; }
strip_wallets "$T/plain"
"$D" --adopt-wallets --from "$T/old" --datadir "$T/plain" > "$T/adopt2.out" 2>&1 || { cat "$T/adopt2.out"; fail "adopt into a folder with a chain refused"; }
grep -q '^result=adopted$' "$T/adopt2.out" || fail "adopt into a folder with a chain did not report adopted"; ok
grep -q '^target_has_chain=1$' "$T/adopt2.out" || fail "existing chain not reported"; ok
start_and_stop "$T/plain" "$T/plain2.log"
[ "$(grep -a -c '\[WalletRecovery\] Preparing' "$T/plain2.log")" -eq 1 ] || fail "existing v2 folder was not converted exactly once"; ok
grep -a -q "Wallet index v3 full-archive metadata-only route" "$T/plain2.log" || fail "existing folder did not run the v3 route"; ok
"$D" --wallet-index-v3-status --datadir "$T/plain" 2>/dev/null | grep -q '^wallet_index_v3_status=ready$' || fail "existing folder is not v3 after its start"; ok

# 8. A reindex option on a recovery folder is refused, and converts nothing.
adopt_into "$T/old" "$T/reindex"
must_exit "$T/reindex" "$T/reindex.log" --reindex-chainstate
[ $? -ne 0 ] || fail "reindex on a recovery folder: exit status 0"; ok
expect_refusal "$T/reindex.log" "cannot be started with a reindex option"
[ ! -e "$T/reindex/blockchain" ] || fail "reindex on a recovery folder: a chain was created"; ok

# 9. A snapshot setting in the configuration of a folder that already has a
#    v2 chain is refused BEFORE the conversion: the index stays v2.
mkdir "$T/plain3"; start_and_stop "$T/plain3" "$T/plain3.log"
strip_wallets "$T/plain3"
"$D" --adopt-wallets --from "$T/old" --datadir "$T/plain3" > /dev/null 2>&1 || fail "second adopt into a folder with a chain refused"
printf 'assumeutxo_snapshot=%s\n' "$T/none.dat" > "$T/plain3/dinero.conf"
must_exit "$T/plain3" "$T/plain3b.log"
[ $? -ne 0 ] || fail "snapshot in configuration (existing chain): exit status 0"; ok
expect_refusal "$T/plain3b.log" "snapshot settings found in its configuration"
[ "$(grep -a -c '\[WalletRecovery\] Preparing' "$T/plain3b.log")" -eq 0 ] || fail "folder was converted although its start was refused"; ok
rm "$T/plain3/dinero.conf"
"$D" --wallet-index-v3-status --datadir "$T/plain3" 2>/dev/null | grep -q '^wallet_index_v3_status=upgrade_available$' || fail "refused start changed the index"; ok

# 10. If the chain storage cannot be put on the layout Orchard needs, the
#     start ends there with the reason, and the index is not converted: the
#     folder must not sync for days towards a block it can never pass.
mkdir "$T/plain4"; start_and_stop "$T/plain4" "$T/plain4.log"
strip_wallets "$T/plain4"
"$D" --adopt-wallets --from "$T/old" --datadir "$T/plain4" > /dev/null 2>&1 || fail "third adopt into a folder with a chain refused"
rm -rf "$T/plain4/blockchain/chaindb.legacy-v1"                 # as if never upgraded…
printf 'bogus' > "$T/plain4/blockchain/chaindb.upgrade-state"   # …and with an upgrade journal nobody understands
must_exit "$T/plain4" "$T/plain4b.log"
[ $? -ne 0 ] || fail "refused storage upgrade: exit status 0"; ok
expect_refusal "$T/plain4b.log" "chain storage could not be prepared for private payments (unknown storage-upgrade journal state)"
[ "$(grep -a -c '\[WalletRecovery\] Preparing' "$T/plain4b.log")" -eq 0 ] || fail "index was converted although the storage step refused"; ok
"$D" --wallet-index-v3-status --datadir "$T/plain4" 2>/dev/null | grep -q '^wallet_index_v3_status=upgrade_available$' || fail "refused storage step changed the index"; ok

# 11. A conversion cut short (a kill or power loss after its rollback copy was
#     written, before the index was committed) leaves a v2 index with that
#     copy beside it. The next start must resume and finish, not refuse: a
#     folder that can never start again is the worst outcome for its owner.
#     The cut-short state is made exactly: a twin of the folder is converted
#     with the offline command, and its rollback copy (a copy of the same v2
#     index) is placed in the folder that was not converted.
cp -R "$T/plain3" "$T/twin"
"$D" --upgrade-wallet-index-v3 --datadir "$T/twin" > "$T/twin.out" 2>&1 || { cat "$T/twin.out"; fail "offline conversion of the twin failed"; }
rollback="$(ls "$T/twin/blockchain"/utxo.v2-pre-v3-*.sqlite 2>/dev/null | head -1)"
[ -n "$rollback" ] || fail "the twin's conversion left no rollback copy"; ok
cp "$rollback" "$T/plain3/blockchain/"
cp "$rollback" "$T/plain3/blockchain/$(basename "$rollback").staging-0123456789abcdef"
"$D" --wallet-index-v3-status --datadir "$T/plain3" 2>/dev/null | grep -q '^wallet_index_v3_status=upgrade_available$' || fail "cut-short fixture is not a v2 index awaiting conversion"; ok
start_and_stop "$T/plain3" "$T/plain3c.log"
[ "$(grep -a -c '\[WalletRecovery\] Preparing' "$T/plain3c.log")" -eq 1 ] || fail "cut-short conversion was not resumed exactly once"; ok
"$D" --wallet-index-v3-status --datadir "$T/plain3" 2>/dev/null | grep -q '^wallet_index_v3_status=ready$' || fail "folder is not v3 after resuming a cut-short conversion"; ok
#     An ordinary folder in the same state is still refused: only a recovery
#     folder converts itself.
mkdir "$T/plain5"; start_and_stop "$T/plain5" "$T/plain5.log"
cp "$rollback" "$T/plain5/blockchain/"
must_exit "$T/plain5" "$T/plain5b.log"
[ $? -ne 0 ] || fail "ordinary folder with a rollback copy: exit status 0"; ok
grep -a -q "Wallet index v3 footprint remains" "$T/plain5b.log" || fail "ordinary folder with a rollback copy was not refused"; ok

# 12. A first start that fails after it created the chain store (here: the
#     RPC port is held by something else, as when the old node is still
#     running) must not leave a folder that refuses every later start.
adopt_into "$T/old" "$T/busy"
python3 -c "
import socket, time
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(('127.0.0.1', $RPC)); s.listen(1); time.sleep(150)" &
HOLDER=$!
sleep 1
must_exit "$T/busy" "$T/busy.log"
[ $? -ne 0 ] || { kill "$HOLDER" 2>/dev/null; fail "start with the RPC port taken: exit status 0"; }; ok
kill "$HOLDER" 2>/dev/null; wait "$HOLDER" 2>/dev/null
[ -e "$T/busy/blockchain/chaindb" ] || fail "port-taken fixture did not get as far as creating the chain store"; ok
start_and_stop "$T/busy" "$T/busy2.log"
grep -a -q "Wallet index v3 full-archive metadata-only route" "$T/busy2.log" || fail "folder unusable after a failed first start"; ok
"$D" --wallet-index-v3-status --datadir "$T/busy" 2>/dev/null | grep -q '^wallet_index_v3_status=ready$' || fail "folder not v3 after recovering from a failed first start"; ok

# 14. The same refusal when no data folder is named and the node is started
#     inside one (the checks in front of the node do not see the folder then).
cd_start() {  # $1 folder to start in, $2 log; the node must exit by itself
    ( cd "$1" && exec "$D" --datadir= $RUN ) > "$2" 2>&1 &
    NODE_PID=$!
    for _ in $(seq 1 60); do kill -0 "$NODE_PID" 2>/dev/null || break; sleep 1; done
    if kill -0 "$NODE_PID" 2>/dev/null; then
        kill -KILL "$NODE_PID"; wait "$NODE_PID" 2>/dev/null; NODE_PID=""
        fail "node kept running in $1 although it had to refuse"
    fi
    wait "$NODE_PID"; local status=$?; NODE_PID=""
    return $status
}
cd_start "$T/unfinished" "$T/cwd-unfinished.log"
[ $? -ne 0 ] || fail "start inside an unfinished folder with no data folder named: exit status 0"; ok
grep -a -q "unfinished wallet copy" "$T/cwd-unfinished.log" || { tail -5 "$T/cwd-unfinished.log"; fail "start inside an unfinished folder was not refused for that reason"; }; ok
[ ! -e "$T/unfinished/blockchain" ] || fail "a chain was created in an unfinished folder"; ok
adopt_into "$T/old" "$T/cwd-complete"
cd_start "$T/cwd-complete" "$T/cwd-complete.log"
[ $? -ne 0 ] || fail "start inside an unprepared recovery folder with no data folder named: exit status 0"; ok
grep -a -q "has not been prepared to rebuild wallet history" "$T/cwd-complete.log" || { tail -5 "$T/cwd-complete.log"; fail "start inside an unprepared recovery folder was not refused for that reason"; }; ok

# 15. The snapshot-option refusal looks at option names, not at values: a
#     recovery folder whose own path contains the word still starts.
adopt_into "$T/old" "$T/my-assumeutxo-test"
start_and_stop "$T/my-assumeutxo-test" "$T/named.log"
grep -a -q "Wallet index v3 full-archive metadata-only route" "$T/named.log" || fail "a recovery folder with 'assumeutxo' in its path did not start"; ok

# 13. A snapshot cannot be loaded into a running recovery folder by RPC
#     either; an ordinary folder gets past that refusal to the usual checks.
printf 'not a snapshot' > "$T/fake.snapshot"
ask_load() {  # $1 datadir, $2 output file
    curl -s --max-time 20 --user "$(cat "$1/.cookie")" -H 'content-type: application/json' \
        --data "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"loadtxoutset\",\"params\":[\"$T/fake.snapshot\"]}" \
        "http://127.0.0.1:$RPC/" > "$2" 2>&1
}
WHILE_RUNNING='ask_load "$T/good" "$T/load-recovery.out"' start_and_stop "$T/good" "$T/good3.log"
grep -q "wallet recovery folder" "$T/load-recovery.out" || { cat "$T/load-recovery.out"; fail "loadtxoutset on a recovery folder was not refused as one"; }; ok
"$D" --wallet-index-v3-status --datadir "$T/good" 2>/dev/null | grep -q '^wallet_index_v3_status=ready$' || fail "recovery folder changed by a refused snapshot load"; ok
mkdir "$T/plain6"
WHILE_RUNNING='ask_load "$T/plain6" "$T/load-plain.out"' start_and_stop "$T/plain6" "$T/plain6.log"
[ -s "$T/load-plain.out" ] || fail "loadtxoutset on an ordinary folder gave no answer"; ok
grep -q "wallet recovery folder" "$T/load-plain.out" && fail "an ordinary folder was refused as a recovery folder"; ok

# The old folder still holds exactly what it held (plus the node's lock file).
[ "$(ls "$T/old" | sort | tr '\n' ' ')" = "dinerod.lock wallet_registry.db wallets " ] || fail "old folder changed: $(ls "$T/old" | tr '\n' ' ')"; ok
echo "wallet recovery folder start-up: all $checks checks passed"
