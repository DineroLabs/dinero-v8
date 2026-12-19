"""Bind manual release packaging to the admitted source and its completed Core CI evidence."""
import argparse
import hashlib
import io
import json
import os
import re
import subprocess
import zipfile

from release_gate import REPO, git
from release_policy import version
from stack import PIN

KEY = re.compile(r"[0-9a-f]{40}")
IMAGE = "ghcr.io/dinerolabs/dinero-v8-shielded-qualification@sha256:"
WORKFLOWS = {".github/workflows/core-tag-release.yml": ("push", "qualification / "),
             ".github/workflows/shielded-stack-qualification.yml": ("workflow_dispatch", "")}

def source(mode, candidate, tag, dispatch_tag, head):
    if tag and (not version(tag) or version(tag)[0] != 8):
        raise ValueError("invalid Core release tag")
    if dispatch_tag and (not version(dispatch_tag) or (tag and tag != dispatch_tag)):
        raise ValueError("conflicting or invalid dispatch tag")
    if candidate:
        if not KEY.fullmatch(candidate) or tag or dispatch_tag or mode == "macos":
            raise ValueError("candidate_source must be one full SHA without a release tag")
        return candidate
    if mode == "macos-desktop" or (mode == "desktop" and not tag):
        raise ValueError("select an explicit immutable candidate or release tag for this packager")
    if tag or dispatch_tag:
        return "refs/tags/" + (tag or dispatch_tag)
    if mode == "linux":
        raise ValueError("Linux packaging requires a candidate_source or release tag")
    # Windows and macOS already support artifact-only builds from the dispatch commit.
    if not KEY.fullmatch(head):
        raise ValueError("invalid dispatch commit")
    return head

def provenance(admitted, candidate, tag):
    if not KEY.fullmatch(admitted) or git("rev-parse", "HEAD") != admitted:
        raise ValueError("desktop checkout differs from the admitted commit")
    selected = source("desktop", candidate, tag, "", admitted)
    if candidate:
        if selected != admitted:
            raise ValueError("candidate source differs from admission")
        return
    # Fetch exactly the requested tag, including when checkout fetched only HEAD.
    subprocess.run(["git", "fetch", "--no-tags", "--depth=1", "origin", f"{selected}:{selected}"], check=True)
    if git("rev-parse", "--verify", selected + "^{commit}") != admitted:
        raise ValueError("release tag differs from admission")

def api(path, paginated=False):
    args = ["gh", "api"]
    if paginated:
        args.extend(["--paginate", "--slurp"])
    return json.loads(subprocess.check_output([*args, f"repos/{REPO}/{path}"]))

def trusted_run(run, harness, default_branch, peel):
    expected = WORKFLOWS.get(run["path"])
    if (expected is None or run["event"] != expected[0] or run["head_sha"] != harness or
            run["head_repository"]["full_name"] != REPO or run["repository"]["full_name"] != REPO):
        raise ValueError("incorrect qualification producer, event or tooling commit")
    ref = run["head_branch"]
    if run["event"] == "push":
        if not version(ref) or peel("refs/tags/" + ref + "^{commit}") != harness:
            raise ValueError("qualification did not run on the immutable release tag")
    elif ref != default_branch:
        raise ValueError("standalone qualification must run from the Core default branch")
    return expected[1]

def validate(record, run_id, attempt, candidate, prior, prior_tag, harness):
    q = record["qualification"]
    if (record["run_id"] != run_id or record["attempt"] != attempt or q["caller"] != REPO or
            q["caller_commit"] != harness or q["candidate"] != candidate or q["harness"] != harness or
            q["prior"] != prior or q["previous_core_tag"] != prior_tag or q["previous_app_tag"] is not None or
            q["vendored"] != PIN or not re.fullmatch(re.escape(IMAGE) + "[0-9a-f]{64}", record["evidence"])):
        raise ValueError("qualification receipt differs from the exact release inputs")
    return record["evidence"]

def verify(selector, candidate, prior, prior_tag, harness):
    if not re.fullmatch(r"[1-9][0-9]*/[1-9][0-9]*", selector):
        raise ValueError("supply qualification_run as RUN_ID/ATTEMPT from one completed Core qualification")
    run_id, attempt = map(int, selector.split("/"))
    path = f"actions/runs/{run_id}"
    run = api(f"{path}/attempts/{attempt}")
    if run["id"] != run_id or run["run_attempt"] != attempt or run["status"] != "completed":
        raise ValueError("qualification attempt is incomplete")
    prefix = trusted_run(run, harness, json.loads(subprocess.check_output(["gh", "api", f"repos/{REPO}"]))["default_branch"],
                         lambda ref: git("rev-parse", "--verify", ref))
    jobs = [j for page in api(f"{path}/attempts/{attempt}/jobs?per_page=100", True) for j in page["jobs"]]
    for required in ("qualify", "release-gate"):
        if [j["conclusion"] for j in jobs if j["name"] == prefix + required] != ["success"]:
            raise ValueError("qualification attempt lacks successful " + required)
    artifacts = [a for page in api(f"{path}/artifacts?per_page=100", True) for a in page["artifacts"]
                 if a["name"] == f"core-qualification-{attempt}" and not a["expired"]]
    if len(artifacts) != 1 or artifacts[0]["size_in_bytes"] > 65536:
        raise ValueError("missing or ambiguous qualification receipt; run standalone qualification once")
    artifact = artifacts[0]
    raw = subprocess.check_output(["gh", "api", f"repos/{REPO}/actions/artifacts/{artifact['id']}/zip"])
    if artifact["digest"] != "sha256:" + hashlib.sha256(raw).hexdigest():
        raise ValueError("qualification artifact digest mismatch")
    with zipfile.ZipFile(io.BytesIO(raw)) as archive:
        if archive.namelist() != ["admission.json"] or archive.getinfo("admission.json").file_size > 32768:
            raise ValueError("unexpected qualification artifact contents")
        record = json.loads(archive.read("admission.json"))
    return validate(record, run_id, attempt, candidate, prior, prior_tag, harness)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest="action", required=True)
    p = modes.add_parser("source")
    p.add_argument("mode", choices=("linux", "windows", "macos", "desktop", "macos-desktop"))
    modes.add_parser("provenance")
    modes.add_parser("verify")
    args = parser.parse_args()
    env = os.environ
    if args.action == "source":
        print("source=" + source(args.mode, env["CANDIDATE_SOURCE"], env["RELEASE_TAG_INPUT"],
                                 env["GITHUB_REF_NAME"] if env["GITHUB_REF_TYPE"] == "tag" else "", env["GITHUB_SHA"]))
    elif args.action == "provenance":
        provenance(env["ADMITTED"], env["CANDIDATE_SOURCE"], env["RELEASE_TAG_INPUT"])
    else:
        print("evidence=" + verify(env["QUALIFICATION_RUN"], env["CANDIDATE"], env["PRIOR"], env["PRIOR_TAG"],
                                   git("rev-parse", "HEAD")))

if __name__ == "__main__":
    main()
