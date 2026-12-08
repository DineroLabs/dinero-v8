"""Require a merged, independently approved fork PR for the pinned patch revision."""
import json
import subprocess
from stack import PIN

def pages(path):
    return [r for page in json.loads(subprocess.check_output(
        ["gh", "api", "--paginate", "--slurp", "repos/" + PIN["repository"] + "/" + path])) for r in page]

def get(path):
    return json.loads(subprocess.check_output(["gh", "api", "repos/" + PIN["repository"] + "/" + path]))

def patch_trees(revision):
    tree = get("git/commits/" + revision)["tree"]["sha"]
    entries = {e["path"]: e["sha"] for e in get("git/trees/" + tree)["tree"]}
    return entries["src"], entries["dinero-qualification"]

def main():
    rev = PIN["revision"]
    for pr in pages(f"commits/{rev}/pulls"):
        reviewed = pr["head"]["sha"]
        if not pr["merged_at"]:
            continue
        if reviewed != rev:
            # A PR can add its CI workflow above the pinned source commit.
            # Both the library and the complete patch/packaging tree must
            # still be byte-for-byte identical at the approved commit.
            relation = get(f"compare/{rev}...{reviewed}")
            if relation["behind_by"] or patch_trees(reviewed) != patch_trees(rev):
                continue
        states = {}
        for r in pages(f"pulls/{pr['number']}/reviews"):
            if r["state"] != "COMMENTED":
                states[r["user"]["login"]] = r
        approved = [r["user"]["login"] for r in states.values() if r["state"] == "APPROVED"
                    and r["commit_id"] == reviewed and r["user"]["login"] != pr["user"]["login"]
                    and r["author_association"] in ("OWNER", "MEMBER", "COLLABORATOR")]
        if approved:
            print(json.dumps({"revision": rev, "reviewed_commit": reviewed, "pull_request": pr["html_url"], "reviewers": approved}, indent=2))
            return
    raise SystemExit("pinned Orchard and Halo 2 patches await independent review at this exact revision")

if __name__ == "__main__":
    main()
