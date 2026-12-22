#!/usr/bin/env python3
"""Fail when a test passes in the ordinary build but not in the Option B build.

Each shard directory is named <on|off>-<number> and holds inventory.json from
ctest --show-only plus first.xml and, after a failure, retry.xml. A test that
only passes alone on the retry is reported, not hidden, and so is a test that
the Option B build disables. ctest adds a fixture's setup test to every shard
that needs it; such a test must pass in each one.
"""
import json
from pathlib import Path
import sys
import xml.etree.ElementTree as ET


def results(path):
    return {case.get("name"): case.get("status") for case in ET.parse(path).getroot().iter("testcase")}


def collect(root, build, shards):
    inventory, status, retried, disabled = None, {}, set(), set()
    for number in range(1, shards + 1):
        shard = root / f"{build}-{number}"
        names = [test["name"] for test in json.loads((shard / "inventory.json").read_text())["tests"]]
        if inventory is not None and names != inventory:
            raise SystemExit(f"{build}: shards list different tests")
        inventory = names
        first = results(shard / "first.xml")
        retry = results(shard / "retry.xml") if (shard / "retry.xml").exists() else {}
        for name, value in first.items():
            passed = value == "run" or retry.get(name) == "run"
            status[name] = status.get(name, True) and passed
            if value != "run" and passed:
                retried.add(name)
            if value == "disabled":
                disabled.add(name)
    missing = set(inventory) - status.keys()
    if missing:
        raise SystemExit(f"{build}: no result for {sorted(missing)}")
    return status, retried, disabled


def main(root, shards):
    on, on_retried, disabled = collect(root, "on", shards)
    off, off_retried, _ = collect(root, "off", shards)
    regressions = sorted(name for name, passed in on.items() if not passed and off.get(name, True) and name not in disabled)
    dropped = sorted(name for name, passed in off.items() if passed and name not in on)
    existing = sorted(name for name, passed in off.items() if not passed)
    print(f"Option B on: {sum(on.values())}/{len(on)} passed. Off: {sum(off.values())}/{len(off)} passed.")
    for title, names in (("Fail in both builds or only in the ordinary one", existing),
                         ("Passed only on a serial retry", sorted(on_retried | off_retried)),
                         ("Disabled in the Option B build", sorted(disabled)),
                         ("Missing from the Option B build", dropped),
                         ("FAIL ONLY WITH OPTION B", regressions)):
        print(f"\n{title}: {len(names)}")
        for name in names:
            print(f"  {name}")
    return 1 if regressions or dropped else 0


if __name__ == "__main__":
    raise SystemExit(main(Path(sys.argv[1]), int(sys.argv[2])))
