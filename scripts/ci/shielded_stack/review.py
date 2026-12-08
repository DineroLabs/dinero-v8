"""Require a merged, independently approved fork PR for the pinned patch revision."""
import json
import subprocess
from stack import PIN

def pages(path):
    return [r for page in json.loads(subprocess.check_output(
        ["gh", "api", "--paginate", "--slurp", "repos/" + PIN["repository"] + "/" + path])) for r in page]

def main():
    rev = PIN["revision"]
    for pr in pages(f"commits/{rev}/pulls"):
        if not pr["merged_at"] or pr["head"]["sha"] != rev:
            continue
        states = {}
        for r in pages(f"pulls/{pr['number']}/reviews"):
            if r["state"] != "COMMENTED":
                states[r["user"]["login"]] = r
        approved = [r["user"]["login"] for r in states.values() if r["state"] == "APPROVED"
                    and r["commit_id"] == rev and r["user"]["login"] != pr["user"]["login"]
                    and r["author_association"] in ("OWNER", "MEMBER", "COLLABORATOR")]
        if approved:
            print(json.dumps({"revision": rev, "pull_request": pr["html_url"], "reviewers": approved}, indent=2))
            return
    raise SystemExit("pinned Orchard and Halo 2 patches await independent review at this exact revision")

if __name__ == "__main__":
    main()
