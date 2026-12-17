"""Use the published Core v8.2.9 archive and source for funded PR rehearsals."""
import argparse
import json
from pathlib import Path
import subprocess

from acquire import candidate_sources, released_archive
from stack import PIN

PRIOR = "c16d8a0a799a9305c8158c8c9c4915e3775aec62"
CHECKSUM = "99724230d5e1d43fe1a5df14f2a5a0258b441daa5a78a33c2e7d2f186e7d7167"


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    for name in ("fork", "prior", "out"):
        ap.add_argument(name, type=Path)
    a = ap.parse_args()
    prior, out = a.prior.resolve(), a.out.resolve()
    if subprocess.check_output(["git", "-C", prior, "rev-parse", "HEAD"], text=True).strip() != PRIOR:
        raise ValueError("wrong development funding revision")
    revision = candidate_sources(a.fork.resolve(), out)
    old = out / "prior"
    old.mkdir()
    release, expected = released_archive("v8.2.9", old)
    if expected != CHECKSUM:
        raise ValueError("v8.2.9 funding archive differs from the pinned release")
    (out / "provenance.json").write_text(json.dumps(dict(purpose="development wallet rehearsal",
        prior=PRIOR, prior_archive_sha256=expected, previous_release=release["html_url"],
        orchard_revision=revision, pins=PIN), indent=2) + "\n")


if __name__ == "__main__":
    main()
