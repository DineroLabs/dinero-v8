#!/bin/sh
# Entrypoint for the official Dinero node image.
#
# The bundled AssumeUTXO snapshot is armed UNCONDITIONALLY — on every start, fresh
# datadir or not — and the daemon's own preconditions decide what to do with it:
#
#   * fresh datadir  -> deferred bootstrap arms, imports once headers reach the base
#     (chainstate_service.cpp, "[snapshot] pending")
#   * existing datadir, chain past the base -> "existing datadir (height N > 0) — NOT
#     auto-loading snapshot"; the flag is inert
#   * existing datadir with persisted AssumeUTXO metadata whose consensus UTXO state is
#     NOT yet at the snapshot base (i.e. the container was restarted mid first-run sync)
#     -> the restore path REHYDRATES from this flag. Without it the daemon logs
#     "Persisted AssumeUTXO metadata exists, but ... no assumeutxo_snapshot path is
#     configured" and exits 2 on every subsequent start, bricking the volume.
#   * a different-base snapshot is still rejected loudly by the daemon's belts.
#
# The earlier "arm only on a fresh datadir" rule (from qt/src/main.cpp:105) keyed off
# the presence of /data/blocks, which the daemon creates seconds into startup — minutes
# BEFORE the import. A restart inside that window dropped the flag and hit exactly the
# fatal branch above. Do not reintroduce it.
#
# --assumeutxo_forward_connect=1 must accompany the snapshot or the active tip is held
# at the snapshot base for the whole genesis->base replay (PR #393), which surfaces to
# users as 0 confirmations for hours.
set -eu

DATADIR="${DINERO_DATADIR:-/data}"
SNAPSHOT="${DINERO_SNAPSHOT:-/opt/dinero/dinero-assumeutxo-222237-v6-full.dat}"
SNAPSHOT_FALLBACKS="${DINERO_SNAPSHOT_FALLBACKS:-/opt/dinero/dinero-assumeutxo-216548-v6-full.dat;/opt/dinero/dinero-assumeutxo-210111-v6-full.dat;/opt/dinero/dinero-assumeutxo-206275-v6-full.dat;/opt/dinero/dinero-assumeutxo-198077-v6-full.dat;/opt/dinero/dinero-assumeutxo-169068-v6-full.dat;/opt/dinero/dinero-assumeutxo-167856-v6-full.dat;/opt/dinero/dinero-assumeutxo-163965-v6-full.dat;/opt/dinero/dinero-assumeutxo-155650-v6-full.dat;/opt/dinero/dinero-assumeutxo-153578-v6-full.dat;/opt/dinero/dinero-assumeutxo-153051-v6-full.dat;/opt/dinero/dinero-assumeutxo-148375-v5.dat;/opt/dinero/dinero-assumeutxo-99677-v4.dat;/opt/dinero/dinero-assumeutxo-73035-v4.dat;/opt/dinero/utxo-snapshot-65300.dat}"

# RPC listens on loopback INSIDE the container only. Binding 0.0.0.0 would expose the
# RPC port to every other container on the same Docker network no matter which ports
# are published — `EXPOSE`/`-p` is not a firewall — and this daemon has no
# `rpcallowip` gate (src/daemon/services/rpc_service.cpp reads `rpcbind` literally),
# so anything that can route to the container IP would get an unauthenticated-by-ACL
# RPC endpoint. `docker exec <c> dinero-cli -datadir=/data ...` runs inside the
# container's network namespace and is unaffected.
#
# DINERO_RPCBIND is a deliberate, documented opt-in for operators who front the RPC
# port themselves. Setting it to 0.0.0.0 publishes RPC to the container network;
# only do that behind an authenticated proxy on a private network.
RPCBIND="${DINERO_RPCBIND:-127.0.0.1}"

# New volumes have no operator-selected legacy IPC consumers. Match the
# packaged fresh-node configuration, which explicitly disables those clients
# on the scheduled Orchard profile. Never infer permission to change an
# existing volume or an explicit configuration/Lightning argument.
config_override=no
for arg in "$@"; do
    case "$arg" in
        -conf|--conf|-conf=*|--conf=*|-config|--config|-config=*|--config=*|\
        -lightning.*|--lightning.*) config_override=yes ;;
    esac
done
mkdir -p "$DATADIR"
if [ "$config_override" = no ] && [ ! -L "$DATADIR" ]; then
    if ! entries=$(find "$DATADIR" -mindepth 1 -maxdepth 1 -print -quit); then
        echo "[entrypoint] cannot inspect datadir; refusing to initialize configuration" >&2
        exit 1
    fi
    if [ -z "$entries" ]; then
        # O_EXCL-style noclobber also preserves a concurrent initializer's file.
        if (umask 077; set -C; printf '%s\n' \
            '# Fresh Docker node: no legacy Lightning IPC consumers configured.' \
            'lightning.oracles.enable=0' > "$DATADIR/dinero.conf"); then
            echo "[entrypoint] initialized fresh-node configuration"
        fi
    fi
fi

# Base flags: serve the network (listen), talk RPC inside the container only.
set -- \
    -datadir="$DATADIR" \
    -printtoconsole=1 \
    -listen=1 \
    -port=20999 \
    -rpcbind="$RPCBIND" \
    -rpcport=20998 \
    "$@"

if [ ! -f "$SNAPSHOT" ]; then
    echo "[entrypoint] bundled primary AssumeUTXO snapshot not found: $SNAPSHOT" >&2
    exit 1
fi
set -- "$@" "--assumeutxo_snapshot=$SNAPSHOT" "--assumeutxo_forward_connect=1"
if [ -n "$SNAPSHOT_FALLBACKS" ]; then
    case "$SNAPSHOT_FALLBACKS" in
        ';'*|*';;'*|*';')
            echo "[entrypoint] empty AssumeUTXO fallback path" >&2
            exit 1 ;;
    esac
    remaining=$SNAPSHOT_FALLBACKS
    while :; do
        case "$remaining" in
            *';'*) fallback=${remaining%%;*}; remaining=${remaining#*;} ;;
            *)     fallback=$remaining; remaining= ;;
        esac
        if [ -z "$fallback" ] || [ ! -f "$fallback" ]; then
            echo "[entrypoint] configured AssumeUTXO fallback not found: $fallback" >&2
            exit 1
        fi
        [ -n "$remaining" ] || break
    done
    set -- "$@" "--assumeutxo_snapshot_fallbacks=$SNAPSHOT_FALLBACKS"
fi

# NEVER echo "$@": a user-supplied -rpcpassword=... (or any other secret flag) would be
# written verbatim into `docker logs`, which is readable by anyone who can reach the
# Docker socket and is routinely shipped to log aggregators.
#
# The startup line below is derived from the FINAL argv rather than from re-testing the
# condition above, so it cannot report the snapshot as armed unless the flags are
# genuinely on the command line. The workflow's restart-regression check asserts on it
# (and on the argv dinerod actually receives).
snapshot_armed=no
forward_connect=no
fallbacks_armed=no
for a in "$@"; do
    case "$a" in
        --assumeutxo_snapshot=*|-assumeutxo_snapshot=*)             snapshot_armed=yes ;;
        --assumeutxo_forward_connect=1|-assumeutxo_forward_connect=1) forward_connect=yes ;;
        --assumeutxo_snapshot_fallbacks=*|-assumeutxo_snapshot_fallbacks=*) fallbacks_armed=yes ;;
    esac
done

# NOTE the field name: rpcbind_default reports what THIS script set, which a trailing
# user-supplied -rpcbind= would override. The two assumeutxo fields are derived from the
# final argv and cannot disagree with it; this one deliberately does not claim to be.
echo "[entrypoint] datadir=$DATADIR rpcbind_default=$RPCBIND assumeutxo_snapshot=$snapshot_armed assumeutxo_fallbacks=$fallbacks_armed assumeutxo_forward_connect=$forward_connect"
echo "[entrypoint] starting dinerod (arguments not logged — they may contain secrets)"
exec dinerod "$@"
