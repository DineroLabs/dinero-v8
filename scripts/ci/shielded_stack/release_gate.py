"""Resolve the preceding published release on the candidate's own Core history."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess

REPO = "DineroLabs/dinero-v8"
FLOOR = "v8.2.9"
VERSION = re.compile(r"v(\d+)\.(\d+)\.(\d+)$")

def git(*args):
    return subprocess.check_output(["git", *args], text=True).strip()

def decisions(releases, candidate, peel, ancestor):
    stable = {r["tag_name"]: r for r in releases if not r["draft"] and not r["prerelease"]
              and r["published_at"] and VERSION.fullmatch(r["tag_name"])}
    if FLOOR not in stable:
        return None
    floor = peel(FLOOR)
    if candidate == floor or ancestor(candidate, floor):
        return None
    if not ancestor(floor, candidate):
        raise ValueError("candidate does not descend from the published v8.2.9 release")
    # The tag being built might already be marked published. Never fund the
    # old wallet with the candidate itself or a release on another branch.
    for tag in sorted(stable, key=lambda t: tuple(map(int, VERSION.fullmatch(t).groups())), reverse=True):
        commit = peel(tag)
        if commit != candidate and ancestor(commit, candidate):
            return tag, commit
    raise ValueError("no previous released Core ancestor")

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("candidate")
    ap.add_argument("--event-tag", help="Core tag being packaged by this run")
    ap.add_argument("--mobile", action="store_true")
    ap.add_argument("--prior-sdk")
    a = ap.parse_args()
    candidate = git("rev-parse", "--verify", "--end-of-options", a.candidate + "^{commit}")
    if a.event_tag and git("rev-parse", "--verify", "refs/tags/" + a.event_tag + "^{commit}") != candidate:
        raise ValueError("selected candidate differs from the triggering release tag")
    pages = json.loads(subprocess.check_output(["gh", "api", "--paginate", "--slurp",
                f"repos/{REPO}/releases?per_page=100"], text=True))
    def ancestor(left, right):
        result = subprocess.run(["git", "merge-base", "--is-ancestor", left, right])
        if result.returncode not in (0, 1):
            raise RuntimeError("cannot determine release ancestry")
        return result.returncode == 0
    releases = [r for page in pages for r in page]
    prior = decisions(releases, candidate, lambda tag: git("rev-parse", "--verify", tag + "^{commit}"), ancestor)
    if a.mobile and prior is not None:
        published = [r for r in releases if not r["draft"] and not r["prerelease"] and
                     r["published_at"] and VERSION.fullmatch(r["tag_name"])]
        if not a.prior_sdk or not re.fullmatch("[0-9a-f]{40}", a.prior_sdk):
            raise ValueError("mobile qualification needs the previous shipped SDK source SHA")
        old = git("rev-parse", a.prior_sdk + "^{commit}")
        if not ancestor(old, candidate):
            raise ValueError("previous SDK is outside candidate history")
        if subprocess.run(["git", "cat-file", "-e", old + ":rust/orchard_backend/Cargo.toml"],
                          stderr=subprocess.DEVNULL).returncode:
            raise ValueError("the previous shipped mobile SDK predates Orchard and cannot fund an old shielded wallet")
        # Receipt-only commits can follow a release. Source code is still built
        # at the app's actual commit; the archive is checked against its locks.
        versions = sorted(published, key=lambda r: tuple(map(int, VERSION.fullmatch(r["tag_name"]).groups())), reverse=True)
        tag = next((r["tag_name"] for r in versions if ancestor(git("rev-parse", r["tag_name"] + "^{commit}"), old)), None)
        if not tag:
            raise ValueError("previous mobile SDK has no published Core ancestor")
        prior = (tag, old)
    lines = [f"active={'true' if prior else 'false'}", "candidate=" + candidate]
    if prior:
        lines.extend(["prior_tag=" + prior[0], "prior=" + prior[1]])
    print("\n".join(lines))
    if output := os.environ.get("GITHUB_OUTPUT"):
        with Path(output).open("a") as f:
            print(*lines, sep="\n", file=f)

if __name__ == "__main__":
    main()
