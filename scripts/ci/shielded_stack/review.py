"""Verify approval of the pinned Orchard and Halo 2 patches before sealing a release."""
import argparse
import hashlib
import json
import subprocess
from stack import PIN

TRUSTED = ("OWNER", "MEMBER", "COLLABORATOR")

def pages(path):
    return [r for page in json.loads(subprocess.check_output(
        ["gh", "api", "--paginate", "--slurp", "repos/" + PIN["repository"] + "/" + path])) for r in page]

def get(path):
    return json.loads(subprocess.check_output(["gh", "api", "repos/" + PIN["repository"] + "/" + path]))

def patch_trees(revision):
    tree = get("git/commits/" + revision)["tree"]["sha"]
    entries = {e["path"]: e["sha"] for e in get("git/trees/" + tree)["tree"]}
    return entries["src"], entries["dinero-qualification"]

def matches_source(revision, head):
    if head == revision:
        return True
    # The reviewed PR can add its workflow above the pinned source commit.
    relation = get(f"compare/{revision}...{head}")
    return relation["behind_by"] == 0 and patch_trees(head) == patch_trees(revision)

def owner_statement(head, comment_id):
    return f"I personally approve Orchard and Halo 2 at {head} for qualification after review {comment_id}."

def comment_evidence(comment):
    fields = {key: comment[key] for key in ("html_url", "created_at", "updated_at", "body")}
    fields["user"] = {key: comment["user"][key] for key in ("id", "login")}
    return fields

def owner_review(pr):
    """Recognize only the specific independent report recorded for this fork PR and head."""
    rule = PIN["owner_review"]
    url = f"https://github.com/{PIN['repository']}/pull/{rule['pull_request']}"
    head = pr["head"]["sha"]
    if pr["html_url"] != url or head != rule["head"] or pr["base"]["ref"] != rule["base"]:
        return None

    comments = pages(f"issues/{pr['number']}/comments")
    review_id = rule["comment_id"]
    report = next((c for c in comments if c["html_url"] == f"{url}#issuecomment-{review_id}"), None)
    # Claude's report was posted through the owner's GitHub account. Bind its exact text
    # to the full reviewed SHA, even though the report's heading abbreviates that SHA.
    if (report is None or report["user"]["id"] != rule["owner_user_id"]
            or hashlib.sha256(report["body"].encode()).hexdigest() != rule["body_sha256"]):
        return None

    statement = owner_statement(head, review_id)
    attestation = next((c for c in comments
                        if c["user"]["id"] == rule["owner_user_id"] and c["user"]["type"] == "User"
                        and c["author_association"] in ("OWNER", "MEMBER")
                        and c.get("performed_via_github_app") is None
                        and c["body"].strip() == statement and c["created_at"] == c["updated_at"]
                        and report["updated_at"] <= c["created_at"]
                        and (not pr["merged_at"] or c["created_at"] <= pr["merged_at"])), None)
    return dict(method="owner_attestation_and_recorded_review",
                independent_review=dict(comment_evidence(report), reviewer=rule["reviewer"],
                                        body_sha256=rule["body_sha256"]),
                owner_attestation=comment_evidence(attestation) if attestation else None)

def show_owner_status():
    rule = PIN["owner_review"]
    pr = get(f"pulls/{rule['pull_request']}")
    evidence = owner_review(pr)
    if not evidence or not matches_source(PIN["revision"], pr["head"]["sha"]):
        raise SystemExit("recorded review does not match the pinned source and current Orchard PR head")
    print("Verified independent review:", evidence["independent_review"]["html_url"])
    if evidence["owner_attestation"]:
        print("Verified owner attestation:", evidence["owner_attestation"]["html_url"])
    else:
        print("Awaiting the owner's personal PR comment:")
        print(owner_statement(rule["head"], rule["comment_id"]))

def release_receipt():
    rev = PIN["revision"]
    for pr in pages(f"commits/{rev}/pulls"):
        reviewed = pr["head"]["sha"]
        if not pr["merged_at"] or not matches_source(rev, reviewed):
            continue
        states = {}
        for r in pages(f"pulls/{pr['number']}/reviews"):
            if r["state"] != "COMMENTED":
                states[r["user"]["login"]] = r
        approved = [r["user"]["login"] for r in states.values() if r["state"] == "APPROVED"
                    and r["commit_id"] == reviewed and r["user"]["login"] != pr["user"]["login"]
                    and r["author_association"] in TRUSTED]
        receipt = dict(revision=rev, reviewed_commit=reviewed, pull_request=pr["html_url"])
        if approved:
            return dict(receipt, method="independent_github_review", reviewers=approved)
        if any(r["state"] == "CHANGES_REQUESTED" and r["commit_id"] == reviewed
               and r["author_association"] in TRUSTED for r in states.values()):
            continue
        evidence = owner_review(pr)
        if evidence and evidence["owner_attestation"]:
            return dict(receipt, **evidence)
    raise SystemExit("pinned Orchard and Halo 2 patches await a merged PR with exact-revision approval")

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--owner-status", action="store_true",
                        help="show the recorded review and pending or posted owner comment before merge")
    if parser.parse_args().owner_status:
        show_owner_status()
    else:
        print(json.dumps(release_receipt(), indent=2))
