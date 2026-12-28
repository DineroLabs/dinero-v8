#!/usr/bin/env bash
# Linux only, needs root. Many tests start nodes on fixed ports between 32768
# and 50999, the range from which Linux also picks ports for outgoing
# connections. A port that such a connection used cannot be opened for a minute
# after it ended, so the node of a test stops at once ("did not answer RPC").
# Let Linux pick from 51000 upwards instead.
#
# Not with ip_local_reserved_ports: Linux starts at a random port and then takes
# the next one that is not reserved, so most programs that ask for any free port
# would get the same one, 51001. The check below looks for that.
set -euo pipefail
sysctl -w net.ipv4.ip_local_port_range="51000 60999"
python3 - <<'PY'
import collections, socket

def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]

ports = collections.Counter(free_port() for _ in range(500))
port, times = ports.most_common(1)[0]
if min(ports) < 51000 or times > 25:
    raise SystemExit(f"free ports are not spread out: {port} came {times} times of 500, lowest {min(ports)}")
print(f"{len(ports)} different ports in 500 tries, lowest {min(ports)}")
PY
