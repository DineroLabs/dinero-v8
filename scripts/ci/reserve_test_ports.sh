#!/usr/bin/env bash
# Linux only, needs root. Many tests start nodes on fixed ports between 32768
# and 50999, the range from which Linux also picks ports for outgoing
# connections. A port that such a connection used cannot be opened for a minute
# after it ended, so the node of a test stops at once ("did not answer RPC").
# Reserved ports are never picked for outgoing connections; a program that asks
# for one by number still gets it.
set -euo pipefail
sysctl -w net.ipv4.ip_local_reserved_ports=32768-50999
[ "$(cat /proc/sys/net/ipv4/ip_local_reserved_ports)" = 32768-50999 ]
