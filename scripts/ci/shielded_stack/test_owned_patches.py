"""Regression coverage for the staged production and compatibility source trees."""
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

from owned_patches import PATCHED, apply_patch, verify_patch

OWNED = Path(__file__).resolve().parents[3] / "rust/owned_sources"
sys.path.insert(0, str(OWNED))
import materialize


class PatchTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.repo = Path(tmp.name) / "workspace with spaces"
        subprocess.run(["git", "init", "-q", str(self.repo)], check=True)
        self.out = self.repo / "private build" / "materialized"
        self.raw = {}
        with tarfile.open(materialize.BUNDLE) as bundle:
            data = bundle.extractfile("dinero-rust-sources.tar.gz").read()
            with tarfile.open(fileobj=io.BytesIO(data)) as crates:
                for name, version in materialize.CRATES.items():
                    relative, _ = PATCHED[name]
                    src = f"dinero-rust-sources/vendor/{name}-{version}/{relative}"
                    dst = self.crate(name) / relative
                    dst.parent.mkdir(parents=True)
                    self.raw[name] = crates.extractfile(src).read()
                    dst.write_bytes(self.raw[name])
                    self.patch(name).write_bytes(bundle.extractfile(name + ".patch").read())

    def crate(self, name):
        return self.out / "overrides" / name

    def patch(self, name):
        return self.out / (name + ".patch")

    def test_nested_checkout_and_cache(self):
        with mock.patch.dict(os.environ, GIT_DIR=str(self.repo / ".git"), GIT_WORK_TREE=str(self.repo)):
            for name in materialize.CRATES:
                apply_patch(name, self.crate(name), self.patch(name))
                verify_patch(name, self.crate(name))
        with mock.patch.object(materialize, "OUTPUT", self.out):
            listing = self.out / "CONTENTS.sha256"
            listing.write_text(json.dumps(materialize.files_hashes(self.out)))
            self.assertTrue(materialize.check_existing())
            # A previous build could record an internally consistent inventory
            # of unmodified files. It must be rejected before Cargo runs.
            (self.crate("orchard") / PATCHED["orchard"][0]).write_bytes(self.raw["orchard"])
            listing.write_text(json.dumps(materialize.files_hashes(self.out)))
            with self.assertRaisesRegex(ValueError, "orchard"):
                materialize.check_existing()

    def test_success_without_applying_change_is_rejected(self):
        for name in PATCHED:
            with self.subTest(name=name), mock.patch("subprocess.run"):
                with self.assertRaisesRegex(ValueError, name):
                    apply_patch(name, self.crate(name), self.patch(name))


if __name__ == "__main__":
    unittest.main()
