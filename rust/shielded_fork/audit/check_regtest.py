#!/usr/bin/env python3
"""Rebuild the migration suites and run the exact regtest proof and accounting controls."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

if not __debug__:
    raise RuntimeError("Regtest audit assertions require unoptimized Python")

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
CASES = [
    "tests::migration_verifier_fingerprints",
    "tests::migration_value_bases_agree_across_roles",
    "tests::migration_fee_equation_with_fixed_message",
    "tests::each_migration_leg_requires_its_own_circuit_and_role",
    "tests::corrupt_authorization_in_either_leg_rejects_the_complete_migration",
    "wallet::tests::individually_authorized_legs_cannot_create_one_extra_unit",
    "tests::migration_requires_unspent_historical_notes_and_a_funded_parent",
    "tests::funded_blocks_reject_replays_and_disconnect_atomically",
    "tests::different_migration_amounts_have_the_same_public_fields_and_reserve_delta",
    "tests::migrate_existing_note_and_spend_restored_credit",
    "tests::entire_note_withdrawal_binds_the_destination_and_debits_the_reserve",
]


def digest(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--report", type=Path)
    parser.add_argument("--pair", type=Path, help="verify the exact saved regtest funding and both signed frames")
    args = parser.parse_args()
    archive = args.archive.resolve()
    subprocess.run([sys.executable, "prepare.py", str(archive)], cwd=ROOT, check=True)
    env = dict(os.environ, CARGO_HOME=str(BUILD / "cargo-home"),
               CARGO_TARGET_DIR=str(BUILD / "target"), CARGO_NET_OFFLINE="true")
    output = subprocess.check_output(
        ["cargo", "test", "--release", "--frozen", "--lib", "--", "--exact",
         "--test-threads=1", "--color=never", *CASES], cwd=ROOT, env=env, text=True)
    print(output, end="")
    passed = {line[5:].removesuffix(" ... ok") for line in output.splitlines() if line.startswith("test ") and line.endswith(" ... ok")}
    if passed != set(CASES):
        raise RuntimeError(f"Unexpected set of passing tests: {sorted(passed)}")
    pair = None
    if args.pair:
        source = args.pair.resolve()
        case = "wallet::tests::verify_archived_migration_pair"
        control = subprocess.check_output(
            ["cargo", "test", "--release", "--frozen", "--lib", "--", "--exact", "--ignored", case],
            env=dict(env, DINERO_AUDIT_REGTEST_FIXTURES=str(source)), cwd=ROOT, text=True)
        assert f"test {case} ... ok" in control and "1 passed; 0 failed" in control
        print(control, end="")
        pair = {name: digest(source / name) for name in ("funding.bundle", "balanced.bin", "extra-una.bin")}
    subprocess.run([sys.executable, str(ROOT / "tests/check_wire.py")], check=True)
    records = subprocess.check_output(
        [str(BUILD / "target/release/dinero-shielded-parameters"), str(ROOT / "window-hints.txt")],
        cwd=ROOT, text=True)
    bases = {parts[1]: parts[4] for line in records.splitlines() if (parts := line.split())[0] == "base"
             and parts[1] in ("value_commit_v", "value_commit_r")}
    assert len(bases) == 2
    tables = {}
    for name in bases:
        path = Path("src/constants/fixed_bases") / (name + ".rs")
        native = digest(BUILD / "deps/orchard" / path)
        assert native == digest(BUILD / "deps/exit-orchard" / path)
        tables[str(path)] = native

    vendor = BUILD / "dinero-rust-sources/vendor/orchard-0.16.0"
    shared = {}
    for path in ("src/circuit.rs", "src/circuit/gadget.rs", "src/circuit/note_commit.rs"):
        sha = digest(vendor / path)
        assert sha == digest(BUILD / "deps/orchard" / path) == digest(BUILD / "deps/exit-orchard" / path)
        shared[path] = sha
    report = dict(network="regtest", archive_sha256=digest(archive),
                  rustc=subprocess.check_output(["rustc", "--version"], cwd=ROOT, text=True).strip(),
                  cargo=subprocess.check_output(["cargo", "--version"], cwd=ROOT, text=True).strip(),
                  passing_tests=CASES, verified_regtest_pair_sha256=pair, encoded_bases=bases, shared_fixed_table_sha256=tables,
                  shared_circuit_source_sha256=shared,
                  migration_vector_sha256=digest(ROOT / "tests/vectors/migration.bin"))
    if args.report:
        args.report.write_text(json.dumps(report, indent=2) + "\n")
    print("Verified the regtest wire vector, generated value bases and shared source files.")


if __name__ == "__main__":
    main()
