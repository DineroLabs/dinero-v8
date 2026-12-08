"""Attach the exact archive which passed the preceding network-disabled CI build."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess

REPO = "DineroLabs/dinero-v8"
ARCHIVE = "dinero-rust-sources.tar.gz"

def eligible(tag):
    version = re.fullmatch(r"v(\d+)\.(\d+)\.(\d+)", tag)
    return bool(version and tuple(map(int, version.groups())) >= (8, 2, 9))

def attach(tag, directory):
    if not eligible(tag):
        return
    source = subprocess.check_output(["git", "rev-parse", "--verify", "refs/tags/" + tag + "^{commit}"], text=True).strip()
    if (directory / "source-commit.txt").read_text().strip() != source:
        raise ValueError("verified archive came from a different commit")
    paths = [directory / ARCHIVE, directory / (ARCHIVE + ".sha256")]
    digests = {}
    for path in paths:
        with path.open("rb") as stream:
            digests[path.name] = "sha256:" + hashlib.file_digest(stream, "sha256").hexdigest()
    if paths[1].read_text().split() != [digests[ARCHIVE].removeprefix("sha256:"), ARCHIVE]:
        raise ValueError("archive differs from the verified checksum")

    def assets():
        release = json.loads(subprocess.check_output(["gh", "api", f"repos/{REPO}/releases/tags/{tag}"]))
        if release["tag_name"] != tag or release["draft"] or release["prerelease"] or not release["published_at"]:
            raise ValueError("a published stable release is required")
        return {a["name"]: a.get("digest") for a in release["assets"]}

    current = assets()
    for name in digests.keys() & current.keys():
        if current[name] != digests[name]:
            raise ValueError(f"existing release asset differs: {name}")
    missing = [p for p in paths if p.name not in current]
    if missing:
        subprocess.run(["gh", "release", "upload", tag, *missing, "--repo", REPO], check=True)
    confirmed = assets()
    if any(confirmed.get(name) != value for name, value in digests.items()):
        raise ValueError("published asset digests differ from the verified run")

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    attach(args.tag, args.directory)
