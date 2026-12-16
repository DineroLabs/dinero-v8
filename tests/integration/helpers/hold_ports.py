#!/usr/bin/env python3
"""Hold the given loopback ports bound while a command runs.

Usage: hold_ports.py PORT [PORT ...] -- COMMAND [ARGS ...]

Regression aid for tests that used to pick fixed ports: occupying those ports
makes the old behaviour fail every time, while a harness that asks the kernel
for free ports is unaffected. A bind that reports EADDRINUSE confirms the port
was already busy. Other bind errors abort setup. The sockets are not inherited
by the command. Exits with the command's exit status.
"""
import errno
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
    try:
        for port in ports:
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            try:
                # Bound, not listening: a daemon cannot bind the port, and a client
                # probing it is refused at once instead of waiting on a silent peer.
                sock.bind(("127.0.0.1", port))
            except OSError as error:
                sock.close()
                if error.errno != errno.EADDRINUSE:
                    raise
            else:
                held.append(sock)
        print(f"[hold_ports] verified busy ports: {ports}", flush=True)
        return subprocess.call(command)
    finally:
        for sock in held:
            sock.close()


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
