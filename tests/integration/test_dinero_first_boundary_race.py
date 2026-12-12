#!/usr/bin/env python3
"""Exercise concurrent first-Orchard parent preparation on isolated regtest nodes."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import gzip
import json
from pathlib import Path
import shutil
import threading

from test_dinero_private_migration import ForkNode


def one_round(daemon, migrator, evidence, number):
    node = ForkNode(daemon, migrator)
    try:
        node.start()
        assert node.rpc("wallet.createhd", [node.wallet, 12, "", node.password])["success"]
        assert node.rpc("wallet.unlock", [node.password, 3600])["success"]
        node.refresh_wallet_binding()
        address = node.rpc("wallet.getnewaddress", ["taproot", "boundary-race"])["address"]
        node.generate(101, address)
        assert node.rpc("getblockcount") == 101
        parent = node.rpc("getbestblockhash")
        gate = threading.Barrier(8)

        def prepare(_):
            gate.wait(timeout=15)
            return node.rpc("mining.getjob", {"address": address})

        with ThreadPoolExecutor(max_workers=8) as workers:
            jobs = list(workers.map(prepare, range(8)))
        assert all(job["height"] == 102 for job in jobs)
        block = node.mine(address)
        assert node.rpc("getblockcount") == 102
        assert node.rpc("getbestblockhash") == block
        node.stop()
        source = node.root / f"process-{node.starts}.log"
        log_text = source.read_text(errors="replace")
        unavailable = log_text.count("Orchard detached ingress unavailable")
        accepted = log_text.count("ACCEPTED height=102")
        assert unavailable == 0 and accepted == 1, (unavailable, accepted)
        log = evidence / f"boundary-{number}.log.gz"
        with source.open("rb") as original, gzip.open(log, "wb", compresslevel=9) as compressed:
            shutil.copyfileobj(original, compressed)
        outcome = {"round": number, "parent_height": 101, "parent": parent,
                   "parallel_jobs": len(jobs), "accepted_height": 102,
                   "accepted_block": block, "unavailable_errors": unavailable,
                   "accepted_log_entries": accepted, "daemon_log": log.name}
        print("PASS first Orchard boundary", json.dumps(outcome, sort_keys=True), flush=True)
        return outcome
    except BaseException as error:
        daemon_alive_at_failure = node.process is not None and node.process.poll() is None
        if node.process is not None:
            try:
                node.stop()
            except Exception:
                pass
        captured = []
        for source in sorted(node.root.glob("process-*.log")):
            log = evidence / f"boundary-{number}-failure-{source.name}.gz"
            with source.open("rb") as original, gzip.open(log, "wb", compresslevel=9) as compressed:
                shutil.copyfileobj(original, compressed)
            captured.append(log.name)
        (evidence / f"boundary-{number}-failure.json").write_text(
            json.dumps({"round": number, "error_type": type(error).__name__,
                        "error": str(error), "daemon_alive_at_failure": daemon_alive_at_failure,
                        "daemon_logs": captured}, indent=2) + "\n")
        raise
    finally:
        if node.process is not None:
            node.stop()
        shutil.rmtree(node.root)


def main():
    if not __debug__:
        raise SystemExit("run without Python optimized mode; assertions are required")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("daemon")
    parser.add_argument("migrator")
    parser.add_argument("evidence", type=Path)
    parser.add_argument("--rounds", type=int, default=3)
    args = parser.parse_args()
    assert 1 <= args.rounds <= 20
    args.evidence.mkdir(parents=True, exist_ok=True)
    rounds, failures = [], []
    for number in range(1, args.rounds + 1):
        try:
            rounds.append(one_round(args.daemon, args.migrator, args.evidence, number))
        except Exception as error:
            failures.append({"round": number, "error_type": type(error).__name__,
                             "error": str(error)})
    (args.evidence / "result.json").write_text(
        json.dumps({"network": "regtest", "requested_rounds": args.rounds,
                    "rounds": rounds, "failures": failures}, indent=2) + "\n")
    if failures:
        raise AssertionError(f"{len(failures)} of {args.rounds} first-boundary rounds failed; see evidence")


if __name__ == "__main__":
    main()
