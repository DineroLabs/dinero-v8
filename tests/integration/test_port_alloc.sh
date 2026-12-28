#!/usr/bin/env bash
# The ports of the integration tests stay below those of outgoing connections
# (from 32768 on Linux), with the wallet socket at +100 included. A port that a
# finished connection still holds stops a node from starting.
set -euo pipefail
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib/port_alloc.sh"
for _ in $(seq 1 20); do
    base=$(alloc_port_base)
    if (( base < 1024 || base + 100 >= 32768 )); then
        echo "FAIL: port ${base}" >&2
        exit 1
    fi
done
echo "PASS: 20 port runs below 32668"
