"""Seal only a complete candidate evidence set for long-term storage."""
import argparse
import json
from pathlib import Path

from stack import PIN, VARIANTS, digest

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("root", type=Path)
    for name in ("candidate", "prior", "harness"):
        ap.add_argument(name)
    a = ap.parse_args()
    required = ["fork-review.json", "shielded-sources/provenance.json",
                "shielded-sources/vendored/dinero-shielded-stack.tar", "cross-verification/cross-verification.json"]
    required += [f"crypto-{stack}/crypto-{stack}.tar.gz" for stack in VARIANTS]
    required += [f"build-{p}-{s}/{p}-{s}.tar.gz" for p in ("linux", "macos", "ios", "android") for s in ("prior", "upstream", "vendored")]
    required += [f"build-{p}-{s}/{p}-{s}.tar.gz" for p in ("ios-device", "android-arm64") for s in ("upstream", "vendored")]
    for platform in ("core", "ios", "android"):
        result = "core-wallet" if platform == "core" else "mobile-wallet"
        for stack in ("upstream", "vendored"):
            name = f"wallets-{platform}/{stack}/{result}.json"
            required.append(name)
            record = json.loads((a.root / name).read_text())
            expected = 4 if platform == "core" else 5
            if len(record["transactions"]) != expected:
                raise ValueError(f"incomplete {name}")
            for tx in record["transactions"]:
                raw = (a.root / name).parent / (tx["txid"] + ".bin")
                if digest(raw) != tx["wire_sha256"] or not tx["block"]:
                    raise ValueError("missing validated transaction bytes")
    for name in required:
        if not (a.root / name).is_file():
            raise ValueError("missing evidence: " + name)
    (a.root / "qualification.json").write_text(json.dumps(dict(candidate=a.candidate, prior=a.prior,
        harness=a.harness, vendored=PIN), indent=2) + "\n")
    hashes = [f"{digest(p)}  {p.relative_to(a.root).as_posix()}\n" for p in sorted(a.root.rglob("*")) if p.is_file()]
    (a.root / "SHA256SUMS").write_text("".join(hashes))

if __name__ == "__main__":
    main()
