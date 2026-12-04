#!/usr/bin/env python3
"""Hold the given loopback ports bound while a command runs.

Usage: hold_ports.py PORT [PORT ...] -- COMMAND [ARGS ...]

Regression aid for tests that used to pick fixed ports: occupying those ports
makes the old behaviour fail every time, while a harness that asks the kernel
for free ports is unaffected. A port that is already in use is skipped; it is
busy either way. The sockets are not inherited by the command.
Exits with the command's exit status.
"""
import socket
import subprocess
import sys


def main(argv):
    if "--" not in argv:
        sys.exit("usage: hold_ports.py PORT [PORT ...] -- COMMAND [ARGS ...]")
    split = argv.index("--")
    ports = [int(p) for p in argv[:split]]
    command = argv[split + 1:]
    if not command:
        sys.exit("hold_ports.py: no command given")

    held = []
    for port in ports:
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        try:
            # Bound, not listening: a daemon cannot bind the port, and a client
            # probing it is refused at once instead of waiting on a silent peer.
            sock.bind(("127.0.0.1", port))
            held.append(sock)
        except OSError:
            sock.close()
    print(f"[hold_ports] holding {len(held)} of {len(ports)} ports", flush=True)
    try:
        return subprocess.call(command)
    finally:
        for sock in held:
            sock.close()


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
