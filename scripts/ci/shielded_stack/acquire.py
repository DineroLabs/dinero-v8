"""Acquire both pinned sources and the stock sources for the wallet-funding release."""
import argparse
import json
from pathlib import Path
import shutil
import subprocess

from release_policy import stable_core
from stack import PIN, REGISTRY, digest, require_digest

def gh(*args):
    return subprocess.check_output(["gh", *args], text=True)

def candidate_sources(fork, out):
    out.mkdir(parents=True, exist_ok=False)
    receipt = subprocess.check_output(["git", "-C", fork, "rev-parse", "HEAD"], text=True).strip()
    if receipt != PIN["revision"]:
        raise ValueError("wrong fork revision")
    base = fork / "dinero-qualification"
    delta = subprocess.check_output(["git", "-C", fork, "diff", "--no-ext-diff", PIN["orchard_base"], "HEAD", "--", "src"])
    if delta != (base / "orchard.patch").read_bytes():
        raise ValueError("Orchard patch does not represent the fork source")
    stock = out / "upstream" / REGISTRY
    stock.parent.mkdir()
    shutil.copy2(base / REGISTRY, stock)
    require_digest(stock, PIN["upstream_archive_sha256"])
    owned = out / "vendored/dinero-shielded-stack.tar"
    owned.parent.mkdir()
    subprocess.run(["python3", base / "pack.py", owned], check=True)
    require_digest(owned, PIN["vendored_archive_sha256"])
    return receipt

def released_archive(tag, old):
    release = json.loads(gh("api", "repos/DineroLabs/dinero-v8/releases/tags/" + tag))
    if release["tag_name"] != tag or not stable_core(release):
        raise ValueError("previous archive must belong to a published stable release")
    assets = {a["name"]: a for a in release["assets"]}
    gh("release", "download", tag, "--repo", "DineroLabs/dinero-v8", "--dir", str(old),
       "--pattern", REGISTRY, "--pattern", REGISTRY + ".sha256")
    expected, name = (old / (REGISTRY + ".sha256")).read_text().split()
    if name.lstrip("*") != REGISTRY or assets[REGISTRY].get("digest") != "sha256:" + expected:
        raise ValueError("prior archive does not match the release asset digest and checksum")
    require_digest(old / REGISTRY, expected)
    return release, expected

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("fork", type=Path)
    ap.add_argument("prior_tag")
    ap.add_argument("out", type=Path)
    a = ap.parse_args()
    out, fork = a.out.resolve(), a.fork.resolve()
    receipt = candidate_sources(fork, out)
    old = out / "prior"
    old.mkdir()
    release, expected = released_archive(a.prior_tag, old)
    (out / "provenance.json").write_text(json.dumps(dict(orchard_revision=receipt,
        previous_release=release["html_url"], prior_archive_sha256=expected, pins=PIN), indent=2) + "\n")

if __name__ == "__main__":
    main()
