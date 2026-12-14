"""Published Core release policy shared by the archive, wallet and Orchard gates."""
import json
import re
import sys

FLOOR_VERSION = (8, 2, 9)
CORE_TAG = re.compile(r"v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(?:-r([1-9][0-9]*))?")

def version(tag):
    match = CORE_TAG.fullmatch(tag)
    return tuple(map(int, match.groups("0"))) if match else None

def published(release):
    return bool(release["published_at"] and not release["draft"] and not release["prerelease"])

def stable_core(release):
    return published(release) and version(release["tag_name"]) is not None

def first_published_floor(releases):
    floor = (r for r in releases if published(r) and (version(r["tag_name"]) or ())[:3] == FLOOR_VERSION)
    return min(floor, key=lambda r: (r["published_at"], version(r["tag_name"])), default=None)

def archive_eligible(tag):
    value = version(tag)
    return value is not None and value[:3] >= FLOOR_VERSION

if __name__ == "__main__":
    # Orchard passes the pages from gh api --paginate --slurp and reads this step output.
    floor = first_published_floor(release for page in json.load(sys.stdin) for release in page)
    print("published_at=" + (floor["published_at"] if floor else ""))
