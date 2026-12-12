"""Published-release and numeric tag policy used by the archive and wallet gates."""
import re

FLOOR_VERSION = (8, 2, 9)
CORE_TAG = re.compile(r"v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(?:-r([1-9][0-9]*))?")

def version(tag):
    match = CORE_TAG.fullmatch(tag)
    return tuple(map(int, match.groups("0"))) if match else None

def published(release):
    return bool(release["published_at"] and not release["draft"] and not release["prerelease"])

def stable_core(release):
    return published(release) and version(release["tag_name"]) is not None

def archive_eligible(tag):
    value = version(tag)
    return value is not None and value[:3] >= FLOOR_VERSION
