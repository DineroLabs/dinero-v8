#!/usr/bin/env python3
"""The committed record matches the prepared sources and refuses any other ones."""
import json
from pathlib import Path
import shutil
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
import prepare  # noqa: E402


def refuses(name, check, *args):
    try:
        check(*args)
    except ValueError as error:
        print(f"PASS refused {name}: {error}")
    else:
        raise SystemExit(f"FAIL accepted {name}")


def main():
    vendor, deps = prepare.BUILD / "dinero-rust-sources/vendor", prepare.BUILD / "deps"
    prepare.check_inputs()
    prepare.check_derived(vendor, deps)
    print("PASS inputs and derived sources match modifications.json")
    with tempfile.TemporaryDirectory() as temp:
        root = Path(temp) / "inputs"
        for name in prepare.INPUTS:
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / name, root / name)
        prepare.check_inputs(root)
        for name in prepare.INPUTS:
            original = (root / name).read_bytes()
            (root / name).write_bytes(original + b"\n")
            refuses(f"edited input {name}", prepare.check_inputs, root)
            (root / name).write_bytes(original)

        copy = Path(temp) / "deps"
        shutil.copytree(deps, copy)
        prepare.check_derived(vendor, copy)
        touched = copy / "orchard/src/constants.rs"
        original = touched.read_bytes()
        touched.write_bytes(original + b"\n")
        refuses("edited derived source", prepare.check_derived, vendor, copy)
        touched.write_bytes(original)
        extra = copy / "orchard/src/extra.rs"
        extra.write_bytes(b"")
        refuses("added derived source", prepare.check_derived, vendor, copy)
        extra.unlink()
        touched.unlink()
        refuses("removed derived source", prepare.check_derived, vendor, copy)
        touched.write_bytes(original)
        shutil.rmtree(copy / "exit-reddsa")
        refuses("missing derived crate", prepare.check_derived, vendor, copy)

        record = Path(temp) / "record.json"
        pinned = json.loads(prepare.RECORD.read_text(encoding="utf-8"))
        pinned["baseline_archive_sha256"] = "0" * 64
        record.write_text(json.dumps(pinned), encoding="utf-8")
        refuses("another baseline archive", prepare.check_inputs, ROOT, record)


if __name__ == "__main__":
    main()
