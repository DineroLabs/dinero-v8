#!/usr/bin/env bash
# Two-chain end-to-end swap: one dinerod and one bitcoind on regtest, Alice and
# Bob each driving their own SwapRunner (tests/wallet/swap_e2e_tool.cpp).
# dinerod runs with transaction-lock enforcement from height 1, so timestamp
# locks are enforced by the chain, not only respected by the engine. It is a
# Utreexo bridge; a stateless CSN node follows it and must validate every swap
# spend, and the 60-second-block rules activate at height 130 (mid-swap).
# Bob's watchtower runs as its own process (dinero-swap-tower) on an inbox dir.
#   usage: swap_e2e_regtest.sh <dinerod> <swap_e2e_tool> <dinero-swap-tower>
#   append tower-first-down or tower-second-down and the intake executable
#   to test signed discovery and failover with two separate local watchers.
# SWAP_TOWER_LIGHT=1 runs the watchtower without Bitcoin Core (a tower built with
# DINERO_SWAP_LIGHT_BTC): Bitcoin headers and broadcasts over Bitcoin P2P, lookups
# to an Esplora server. For scenarios that keep Bitcoin's clock at the wall clock
# (tower-claim): a header days ahead of the tower's own clock is, rightly, refused.
set -euo pipefail
. "$(cd "$(dirname "$0")" && pwd)/swap_regtest_lib.sh"
DINEROD=${1:?dinerod}; TOOL=${2:?swap_e2e_tool}; TOWER=${3:?dinero-swap-tower}
# Each scenario owns fresh chains. Timestamp-refund scenarios advance Bitcoin
# MTP; sharing that clock eventually puts a later offer beyond the real payer
# owner's seven-day authorization bound. Never relax that bound for a fixture.
if [[ $# -eq 3 ]]; then
  rc=0
  for scenario in happy din-cpfp stale-clocks tower-claim tower-silent din-sign-first din-race race-late-reveal race-reorg offline tower-refund race-refund-overtaken; do
    "$0" "$@" "$scenario" || rc=1
  done
  exit "$rc"
fi
SCENARIO=${4:?scenario}
case "$SCENARIO" in
  tower-first-down|tower-second-down) INTAKE=${5:?dinero-swap-tower-intake} ;;
  happy|din-cpfp|stale-clocks|tower-claim|tower-silent|din-sign-first|din-race|race-late-reveal|race-reorg|offline|tower-refund|race-refund-overtaken) ;;
  *) echo "Unknown swap fixture scenario: $SCENARIO" >&2; exit 1 ;;
esac
# macOS mktemp without a template can ignore a test-specific TMPDIR.
# The fixture daemon verifies the datadir is beneath its own temporary root.
DIR=$(mktemp -d "${TMPDIR:-/tmp}/din-swap.XXXXXXXX")
# This topology owns five listeners through base+23. Probe the whole range
# before starting it: another CTest daemon may already own a randomly chosen
# RPC port, in which case the CSN silently waits for a node that never starts.
source "$(cd "$(dirname "${BASH_SOURCE[0]}")/../integration/lib" && pwd)/port_alloc.sh"
DPORT=$(alloc_port_base 24); DP2P=$((DPORT + 7)); BPORT=$((DPORT + 13))
CPORT=$((DPORT + 21)); CP2P=$((DPORT + 23))
BP2P=$((DPORT + 15)); EPORT=$((DPORT + 17))   # light tower only: bitcoind's P2P port, the Esplora test server
CONSENSUS=(--consensus-contextual-locks-height=1 --consensus-sixty-second-height=130)
BCLI=(bitcoin-cli -regtest -datadir="$DIR/btc" -rpcport=$BPORT -rpcuser=test -rpcpassword=test)
cleanup() { local status=$?
            for pid in "${WPID:-}" "${FPID:-}" "${FIPID:-}" "${IPID:-}" "${TPID:-}"; do
              [[ -n "$pid" ]] && kill "$pid" 2>/dev/null || true
            done
            [[ -n "${EPID:-}" ]] && kill "$EPID" 2>/dev/null || true
            "${BCLI[@]}" stop >/dev/null 2>&1 || true
            [[ -n "${CPID:-}" ]] && kill "$CPID" 2>/dev/null || true
            [[ -n "${NPID:-}" ]] && kill "$NPID" 2>/dev/null || true
            sleep 1
            if [[ -n "${KEEP_LOGS:-}" ]]; then cp "$DIR"/*.log "$KEEP_LOGS"/ 2>/dev/null || true; fi
            rm -rf "$DIR"
            exit "$status"; }
trap cleanup EXIT
dcall() {  # <method> <params-json> -> result (exits on error)
  local body; body=$(python3 -c 'import sys,json;print(json.dumps({"jsonrpc":"2.0","id":1,"method":sys.argv[1],"params":json.loads(sys.argv[2])}))' "$1" "$2")
  local resp; resp=$(curl -s --max-time 60 -u test:test -H 'Content-Type: application/json' -d "$body" "http://127.0.0.1:${DPORT}/")
  python3 -c 'import sys,json
d=json.loads(sys.argv[1]); e=d.get("error")
if e: sys.stderr.write("RPC error %s: %s\n"%(sys.argv[2],e)); sys.exit(1)
r=d.get("result"); print(r if isinstance(r,str) else json.dumps(r))' "$resp" "$1"
}

mkdir -p "$DIR/din" "$DIR/csn" "$DIR/btc" "$DIR/swaps" "$DIR/inbox"; chmod 700 "$DIR/inbox"
"$DINEROD" -regtest -daemon=0 -server -rpcuser=test -rpcpassword=test -rpcport=$DPORT -port=$DP2P \
  -datadir="$DIR/din" -listenonion=0 -discover=0 -dnsseed=0 -fixedseeds=0 \
  --utreexo=1 --utreexo-bridge=1 "${CONSENSUS[@]}" >"$DIR/din.log" 2>&1 & NPID=$!
BTC_NET=(-listen=0)
[[ -n "${SWAP_TOWER_LIGHT:-}" ]] && BTC_NET=(-listen=1 -bind=127.0.0.1 -port=$BP2P -txindex=1 -dnsseed=0 -fixedseeds=0)
bitcoind -regtest -datadir="$DIR/btc" "${BTC_NET[@]}" -rpcport=$BPORT -rpcuser=test -rpcpassword=test \
  -daemon -fallbackfee=0.0002 >/dev/null
for _ in $(seq 1 90); do
  if ! kill -0 "$NPID" 2>/dev/null; then tail -5 "$DIR/din.log"; exit 1; fi
  dcall getblockcount '[]' >/dev/null 2>&1 && break
  sleep 1
done
swap_require_regtest dinerod "$(dcall getblockchaininfo '[]')"
for _ in $(seq 1 60); do "${BCLI[@]}" getblockchaininfo >/dev/null 2>&1 && break; sleep 0.5; done
swap_require_regtest bitcoind "$("${BCLI[@]}" getblockchaininfo)"

# Alice's Dinero wallet (funds the DIN lock).
dcall wallet.createhd '["alice"]' >/dev/null
dcall wallet.encrypt '["pw-swap-e2e"]' >/dev/null
dcall wallet.unlock '["pw-swap-e2e", 3600]' >/dev/null
DADDR=$(dcall wallet.getnewaddress '["taproot","mine"]' | python3 -c 'import sys,json
s=sys.stdin.read().strip()
try: print(json.loads(s)["address"])
except Exception: print(s)')
# The two short signature/race cases need their first funding block at the
# activation boundary; longer runner scenarios cross it from height 110.
INITIAL_HEIGHT=110
case "$SCENARIO" in din-sign-first|din-race) INITIAL_HEIGHT=129 ;; esac
dcall generatetoaddress "[$INITIAL_HEIGHT, \"$DADDR\"]" >/dev/null

# Bob's Bitcoin wallet (funds the BTC lock).
"${BCLI[@]}" createwallet bob >/dev/null
BADDR=$("${BCLI[@]}" getnewaddress)
"${BCLI[@]}" generatetoaddress 101 "$BADDR" >/dev/null

# A stateless Utreexo (CSN) node following the bridge: it must validate every
# block the swaps produce, using only the proofs the bridge serves.
"$DINEROD" -regtest -daemon=0 -server -rpcuser=test -rpcpassword=test -rpcport=$CPORT -port=$CP2P \
  -datadir="$DIR/csn" -listenonion=0 -discover=0 -dnsseed=0 -fixedseeds=0 \
  --utreexo=1 --utreexo-stateless=1 --connect="127.0.0.1:$DP2P" "${CONSENSUS[@]}" >"$DIR/csn.log" 2>&1 & CPID=$!
ccall() { DPORT=$CPORT dcall "$@"; }

# Bob's watchtower: its own process, its own RPC connections, no keys.
if [[ -n "${SWAP_TOWER_LIGHT:-}" ]]; then
  python3 "$(cd "$(dirname "$0")" && pwd)/esplora_regtest_shim.py" $EPORT $BPORT test test >"$DIR/esplora.log" 2>&1 & EPID=$!
  for _ in $(seq 1 50); do curl -s -m 5 "http://127.0.0.1:$EPORT/blocks/tip/height" | grep -q '^[0-9]' && break; sleep 0.2; done
  TOWER_BTC=(--btc-backend light --btc-servers "http://127.0.0.1:$EPORT" --btc-peers 127.0.0.1 --btc-peer-port $BP2P)
else
  TOWER_BTC=(--btc-rpc 127.0.0.1:$BPORT --btc-auth test:test)
fi
TOWER_ARGS=(--din-rpc 127.0.0.1:$DPORT --din-auth test:test "${TOWER_BTC[@]}"
            --din-hrp rdin --btc-chain regtest --interval 1 --escalate-after 5)
"$TOWER" --inbox "$DIR/inbox" "${TOWER_ARGS[@]}" >"$DIR/tower.log" 2>&1 & TPID=$!

rc=0
echo "=== $SCENARIO ==="
WALLET=("$TOOL" "$SCENARIO" "$DIR/swaps" "$DPORT" "$BPORT" test test "$DADDR" "$BADDR" "$DIR/inbox")
if [[ "$SCENARIO" == tower-first-down || "$SCENARIO" == tower-second-down ]]; then
  # Two independent intakes and watchers. Only stop children of this fixture,
  # after both processes have acknowledged the exact same package on disk.
  mkdir -m 700 "$DIR/other" "$DIR/swaps/first" "$DIR/swaps/second"
  FIRST=$((DPORT + 18)); SECOND=$((DPORT + 19))
  LIVE=$FIRST; DROP=$SECOND
  if [[ "$SCENARIO" == tower-first-down ]]; then LIVE=$SECOND; DROP=$FIRST; fi
  "$TOWER" --inbox "$DIR/other" "${TOWER_ARGS[@]}" >"$DIR/other.log" 2>&1 & FPID=$!
  "$INTAKE" --inbox "$DIR/inbox" --listen 127.0.0.1:$LIVE --network regtest >"$DIR/live-http.log" 2>&1 & IPID=$!
  "$INTAKE" --inbox "$DIR/other" --listen 127.0.0.1:$DROP --network regtest >"$DIR/drop-http.log" 2>&1 & FIPID=$!
  for p in "$FIRST" "$SECOND"; do
    for _ in $(seq 1 50); do
      curl -fsS -m 2 "http://127.0.0.1:$p/v1/health" 2>/dev/null | grep -q '"ok":true' && break
      sleep 0.2
    done
    curl -fsS -m 2 "http://127.0.0.1:$p/v1/health" | grep -q '"ok":true'
  done
  "${WALLET[@]}" "$FIRST" "$SECOND" & WPID=$!
  ready=0
  for _ in $(seq 1 600); do
    kill -0 "$WPID" 2>/dev/null || break
    for ack in "$DIR/inbox/"*.armed; do
      [[ -f "$ack" && -f "$DIR/other/${ack##*/}" ]] || continue
      pkg=${ack%.armed}.pkg
      cmp -s "$pkg" "$DIR/other/${pkg##*/}" && ready=1
    done
    [[ "$ready" == 1 ]] && break
    sleep 0.2
  done
  if [[ "$ready" != 1 ]]; then echo "FAIL two matching armed packages were required"; exit 1; fi
  kill "$FIPID" "$FPID"
  wait "$FIPID" 2>/dev/null || true; FIPID=
  wait "$FPID" 2>/dev/null || true; FPID=
  if curl -s -m 2 "http://127.0.0.1:$DROP/v1/health" >/dev/null; then echo "FAIL tower still answers"; exit 1; fi
  curl -fsS -m 2 "http://127.0.0.1:$LIVE/v1/health" | grep -q '"ok":true'
  echo "  OK   both watchers armed identical copies, then $SCENARIO verified over HTTP"
  touch "$DIR/swaps/tower-stopped"
  wait "$WPID" || rc=1; WPID=
else
  "${WALLET[@]}" || rc=1
fi
echo "=== CSN node ==="
TIP=$(dcall getbestblockhash '[]'); HEIGHT=$(dcall getblockcount '[]')
for _ in $(seq 1 120); do [[ "$(ccall getbestblockhash '[]' 2>/dev/null)" == "$TIP" ]] && break; sleep 1; done
CTIP=$(ccall getbestblockhash '[]' 2>/dev/null || echo none)
if [[ "$CTIP" == "$TIP" ]]; then
  echo "  OK   CSN node validated the whole swap chain to height $HEIGHT (tip ${TIP:0:16})"
else
  echo "  FAIL CSN node tip ${CTIP:0:16} != bridge tip ${TIP:0:16} (height $HEIGHT)"; rc=1
  echo "  CSN RPC port $CPORT; bridge RPC port $DPORT"
  if ! kill -0 "$CPID" 2>/dev/null; then
    echo "  CSN daemon exited before reaching the bridge tip"
  fi
  grep -iE "failed to bind socket|RPC listener bind/listen failed" "$DIR/csn.log" | tail -5 || true
  grep -iE "reject|invalid|fail" "$DIR/csn.log" | tail -15
fi
SIXTY=$(dcall getblockchaininfo '[]' | python3 -c 'import sys,json; d=json.load(sys.stdin); print(d.get("blocks"))')
[[ "$SIXTY" -gt 130 ]] && echo "  OK   swaps ran across the 60-second activation (height 130, tip $SIXTY)" \
  || { echo "  FAIL chain never crossed height 130"; rc=1; }
echo "=== tower log ==="; grep -v "not observed" "$DIR/tower.log" | sed 's|'"$DIR"'/inbox/||' || true
[[ $rc -eq 0 ]] && echo "SWAP E2E: PASS" || { echo "SWAP E2E: FAIL"; tail -20 "$DIR/din.log"; exit 1; }
