"""Read the current and previously shipped Core pins from the mobile application's own history."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess

def git(*args):
    return subprocess.check_output(["git", *args], text=True).strip()

def ios_pin(contents):
    section = re.search(r"(?ms)^## NodeCore[^\n]*\n(.*?)(?=^## |\Z)", contents)
    if not section:
        raise ValueError("missing NodeCore XCFramework provenance")
    for pattern in (r"SDK receipt-only commit\s+`([a-f0-9]{40})`",
                    r"- build commit: dinero-v8\s+`([a-f0-9]{40})`"):
        matches = re.findall(pattern, section.group(1))
        if len(matches) == 1:
            return matches[0]
    raise ValueError("ambiguous iOS NodeCore source; record the exact SDK build commit")

def pin(platform, ref):
    if platform == "ios":
        return ios_pin(git("show", ref + ":DineroDPI/Libraries/PROVENANCE.md"))
    row = git("ls-tree", ref, "native-nodecore/upstream")
    match = re.fullmatch(r"160000 commit ([a-f0-9]{40})\tnative-nodecore/upstream", row)
    if not match:
        raise ValueError("missing Android NodeCore gitlink")
    return match.group(1)

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("platform", choices=("android", "ios"))
    a = ap.parse_args()
    current = git("rev-parse", "HEAD")
    repo = {"ios": "DineroLabs/DineroDPI", "android": "DineroLabs/DineroDPIAndroid"}[a.platform]
    pages = json.loads(subprocess.check_output(["gh", "api", "--paginate", "--slurp", f"repos/{repo}/releases?per_page=100"]))
    stable = sorted((r for page in pages for r in page if r["published_at"] and not r["draft"] and not r["prerelease"]),
                    key=lambda r: r["published_at"], reverse=True)
    for r in stable:
        tag = "refs/tags/" + r["tag_name"]
        head = git("rev-parse", "--verify", tag + "^{commit}")
        result = subprocess.run(["git", "merge-base", "--is-ancestor", head, current])
        if result.returncode not in (0, 1):
            raise RuntimeError("cannot establish previous mobile release history")
        if head == current or result.returncode:
            continue
        fields = {"candidate": pin(a.platform, current), "prior": pin(a.platform, head), "previous_app": r["tag_name"]}
        with Path(os.environ["GITHUB_OUTPUT"]).open("a") as out:
            for k, v in fields.items():
                print(f"{k}={v}", file=out)
        return
    raise ValueError("no preceding published mobile release on candidate history")

if __name__ == "__main__":
    main()
