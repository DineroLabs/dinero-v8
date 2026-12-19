"""Seal only a complete candidate evidence set for long-term storage."""
import argparse
import json
import re
from pathlib import Path

from stack import PIN, VARIANTS, digest
from release_gate import FIRST_APPS, MOBILE_FLOOR, PRE_ORCHARD

def verify_rollback(record, platform, stack, prior_source, candidate_source):
    """A stock build of new code is not a rollback to the funding version."""
    if platform == "core":
        binaries = record["binaries"]
        if not re.fullmatch(r"[0-9a-f]{64}", binaries["prior"]) or binaries["prior"] != binaries["rollback"]:
            raise ValueError("rollback daemon differs from funding daemon")
    else:
        prior, candidate, rollback = record["builds"]
        if (prior != rollback or prior["variant"] != "prior" or candidate["variant"] != stack or
                prior["source"] != prior_source or candidate["source"] != candidate_source):
            raise ValueError("wallet SDK source or rollback mismatch")

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("root", type=Path)
    for name in ("candidate", "prior", "harness"):
        ap.add_argument(name)
    for name in ("caller", "caller-commit", "prior-tag", "prior-app"):
        ap.add_argument("--" + name, required=True)
    ap.add_argument("--shipped-sdk", default="")
    a = ap.parse_args()
    kind = "upgrade"
    if a.prior == a.candidate and a.shipped_sdk != a.prior:
        if (a.candidate != MOBILE_FLOOR or a.prior_tag != "v8.2.9" or a.caller not in FIRST_APPS or
                a.prior_app != FIRST_APPS[a.caller] or a.shipped_sdk != PRE_ORCHARD):
            raise ValueError("self-funding is restricted to the first mobile baseline control")
        kind = "initial-mobile-control"
    elif a.caller != "DineroLabs/dinero-v8" and a.shipped_sdk != a.prior:
        raise ValueError("upgrade funding differs from the shipped SDK")
    elif a.prior == a.candidate:
        kind = "unchanged-mobile-sdk"
    if a.caller != "DineroLabs/dinero-v8" and not a.prior_app:
        raise ValueError("missing previous published mobile app")
    required = ["fork-review.json", "shielded-sources/provenance.json",
                "shielded-sources/vendored/dinero-shielded-stack.tar", "cross-verification/cross-verification.json"]
    required += [f"crypto-{stack}/crypto-{stack}.tar.gz" for stack in VARIANTS]
    required += [f"build-{p}-{s}/{p}-{s}.tar.gz" for p in ("linux", "macos", "ios", "android") for s in ("prior", "upstream", "vendored")]
    required += [f"build-{p}-{s}/{p}-{s}.tar.gz" for p in ("ios-device", "android-arm64") for s in ("upstream", "vendored")]
    for platform, api in (("core", None), ("ios", None), ("android", 35), ("android-api28", 28), ("android-api29", 29)):
        result = "core-wallet" if platform == "core" else "mobile-wallet"
        for stack in ("upstream", "vendored"):
            name = f"wallets-{platform}/{stack}/{result}.json"
            required.append(name)
            record = json.loads((a.root / name).read_text())
            verify_rollback(record, platform, stack, a.prior, a.candidate)
            expected = 4 if platform == "core" else 5
            if len(record["transactions"]) != expected:
                raise ValueError(f"incomplete {name}")
            if platform != "core":
                checks = record["checks"]
                needed = {"prior_funded_upgrade_and_spend", "seed_recovery_and_spend", "rollback_spend"}
                txs = record["transactions"]
                prior = record["builds"][0]
                funding = record["prior_funding"]
                if (not record["same_datadir"] or set(checks) != needed or
                        [checks[k] for k in ("prior_funded_upgrade_and_spend", "seed_recovery_and_spend",
                                             "rollback_spend")] != [txs[i]["txid"] for i in (1, 2, 4)] or
                        len({tx["txid"] for tx in txs}) != 5 or
                        funding != dict(txid=txs[0]["txid"], prior_sdk_sha256=prior["sdk_sha256"],
                                        owner_una=200000, recovery_una=70000)):
                    raise ValueError(f"incomplete mobile compatibility checks in {name}")
                if api is not None:
                    activation = record["candidate_activation"]
                    if (not activation or activation["android_api"] != api or activation["height"] != 103 or activation["parent"] == activation["tip"] or
                            activation["tip"] != txs[0]["parent"] or not all(
                                re.fullmatch(r"[0-9a-f]{64}", activation[k])
                                for k in ("parent", "tip", "sealed_sha256", "completed_sha256"))):
                        raise ValueError(f"missing Android activation journal evidence in {name}")
            for tx in record["transactions"]:
                raw = (a.root / name).parent / (tx["txid"] + ".bin")
                if digest(raw) != tx["wire_sha256"] or not tx["block"]:
                    raise ValueError("missing validated transaction bytes")
    for name in required:
        if not (a.root / name).is_file():
            raise ValueError("missing evidence: " + name)
    (a.root / "qualification.json").write_text(json.dumps(dict(candidate=a.candidate, prior=a.prior,
        harness=a.harness, caller=a.caller, caller_commit=a.caller_commit, previous_core_tag=a.prior_tag,
        previous_app_tag=a.prior_app or None, previous_app_sdk=a.shipped_sdk or None,
        qualification_kind=kind, vendored=PIN), indent=2) + "\n")
    hashes = [f"{digest(p)}  {p.relative_to(a.root).as_posix()}\n" for p in sorted(a.root.rglob("*"))
              if p.is_file() and p != a.root / "SHA256SUMS"]
    (a.root / "SHA256SUMS").write_text("".join(hashes))

if __name__ == "__main__":
    main()
