#!/usr/bin/env python3
"""On a brand-new folder, the first RPC answer must come from the node that stays.

A new folder is started twice: a short set-up pass writes the genesis records,
then the real node upgrades the storage and runs. The set-up pass used to open
the RPC listener too, so a client could get an answer, or create a wallet, and
then lose the node for the length of a full stop and start.
Usage: CYCLE_DAEMON MIGRATOR
"""
import os
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_orchard_multinode_cycle import Miner  # noqa: E402


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def main():
    require(len(sys.argv) == 3, __doc__)
    os.environ["DINERO_TEST_AUTOMATIC_STORAGE_UPGRADE"] = "1"
    node = Miner(sys.argv[1], sys.argv[2])
    print(f"Private isolated evidence: {node.root}", flush=True)
    try:
        node.start()
        log = (node.root / "process-1.log").read_text(errors="replace")
        set_up, ended, real = log.partition("Fresh store genesis records persisted")
        require(ended, "the set-up pass did not run")
        require("Shielded-state storage upgraded" in real, "the real start did not upgrade the storage")
        require("RPC server ready at" in real, "the real start did not open RPC")
        require("RPC server ready at" not in set_up, "the set-up pass opened RPC and then went away")
        require("external listeners stay closed" in set_up, "the set-up pass did not say its listeners stay closed")
        node.stop()
        node.start()  # an existing folder has no set-up pass
        log = (node.root / "process-2.log").read_text(errors="replace")
        require("Fresh store genesis records" not in log and "listeners stay closed" not in log,
                "an existing folder ran the set-up pass")
        print("PASS a new folder opens RPC once, for the node that stays", flush=True)
    finally:
        if node.process is not None and node.process.poll() is None:
            node.stop()


if __name__ == "__main__":
    main()
