"""Resolve the preceding published release on the candidate's own Core history."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess

from release_policy import first_published_floor, stable_core, version

REPO = "DineroLabs/dinero-v8"
def git(*args):
    return subprocess.check_output(["git", *args], text=True).strip()

def uses_owned_sources(candidate):
    return subprocess.run(["git", "cat-file", "-e",
                           candidate + ":rust/owned_sources/dinero-shielded-stack.tar"],
                          stderr=subprocess.DEVNULL).returncode == 0

def decisions(releases, candidate, peel, ancestor):
    stable = {r["tag_name"]: r for r in releases if stable_core(r)}
    first = first_published_floor(stable.values())
    if first is None:
        return None
    floor = peel(first["tag_name"])
    if candidate == floor or ancestor(candidate, floor):
        return None
    if not ancestor(floor, candidate):
        raise ValueError("candidate does not descend from the published v8.2.9 release")
    # The tag being built might already be marked published. Never fund the
    # old wallet with the candidate itself or a release on another branch.
    for tag in sorted(stable, key=version, reverse=True):
        commit = peel(tag)
        if commit != candidate and ancestor(commit, candidate):
            return tag, commit
    raise ValueError("no previous released Core ancestor")

# These are the last published mobile releases before Orchard. Only the
# unmodified, published Core v8.2.9 SDK can establish the initial baseline.
MOBILE_FLOOR = "c16d8a0a799a9305c8158c8c9c4915e3775aec62"
PRE_ORCHARD = "a2f071fd3311ed7367be6d3cb1d0c4ffb8128314"
FIRST_APPS = {"DineroLabs/DineroDPI": "v1.3.6", "DineroLabs/DineroDPIAndroid": "android-v0.4.3"}


def baseline_control(releases, candidate, old, caller, app, peel):
    if candidate != MOBILE_FLOOR:
        return False
    if (old != PRE_ORCHARD or caller not in FIRST_APPS or app != FIRST_APPS[caller] or
            not any(stable_core(r) and r["tag_name"] == "v8.2.9" for r in releases) or
            peel("v8.2.9") != MOBILE_FLOOR or peel("v8.1.9") != PRE_ORCHARD):
        raise ValueError("initial Orchard control requires the published v8.2.9 SDK and original app pins")
    return True


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("candidate")
    ap.add_argument("--event-tag", help="Core tag being packaged by this run")
    ap.add_argument("--mobile", action="store_true")
    ap.add_argument("--prior-sdk")
    ap.add_argument("--prior-app")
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
    prior = decisions(releases, candidate, lambda tag: git("rev-parse", "--verify", "refs/tags/" + tag + "^{commit}"), ancestor)
    if prior is None and uses_owned_sources(candidate):
        raise ValueError("Option A owned sources require a previously published v8.2.9 baseline and funded upgrade qualification")
    if a.mobile and prior is None and baseline_control(
            releases, candidate, a.prior_sdk, os.environ.get("GITHUB_REPOSITORY"), a.prior_app,
            lambda tag: git("rev-parse", "--verify", "refs/tags/" + tag + "^{commit}")):
        # Run the entire qualification suite for the first Orchard SDK. The
        # funding control is rebuilt from the published Core release. The
        # pre-Orchard app cannot be represented as a funded shielded wallet.
        prior = ("v8.2.9", MOBILE_FLOOR)
    elif a.mobile and prior is not None:
        published = [r for r in releases if stable_core(r)]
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
        versions = sorted(published, key=lambda r: version(r["tag_name"]), reverse=True)
        tag = next((r["tag_name"] for r in versions if ancestor(git("rev-parse", "refs/tags/" + r["tag_name"] + "^{commit}"), old)), None)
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
