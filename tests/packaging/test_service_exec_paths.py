#!/usr/bin/env python3
"""The shipped node services allow no program to run from a folder they can write to."""
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[2]
UNITS = ("debian/dinero-core.dinero.service", "share/systemd/dinero.service.example")
SHARED = {"/", "/tmp", "/var/tmp", "/dev/shm"}


def problems(name):
    values = {}
    for line in (ROOT / name).read_text(encoding="utf-8").splitlines():
        key, separator, value = line.partition("=")
        if separator and not line.startswith("#"):
            values.setdefault(key, []).extend(value.split())
    paths = lambda key: {p.lstrip("-+") for p in values.get(key, [])}  # noqa: E731
    writable, blocked, allowed = paths("ReadWritePaths"), paths("NoExecPaths"), paths("ExecPaths")
    program = values["ExecStart"][0]
    if not writable:
        yield "no ReadWritePaths found; the check would prove nothing"
    for missing in sorted((writable | SHARED) - blocked):
        yield f"{missing} is not in NoExecPaths"
    if program not in allowed:
        yield f"{program} is not in ExecPaths, the service could not start"
    for path in sorted(allowed):
        if any(path == w or path.startswith(w.rstrip("/") + "/") for w in writable):
            yield f"ExecPaths allows {path}, which the service can write to"


failed = [f"{unit}: {problem}" for unit in UNITS for problem in problems(unit)]
print("\n".join(failed) or f"PASS {len(UNITS)} service files")
sys.exit(bool(failed))
