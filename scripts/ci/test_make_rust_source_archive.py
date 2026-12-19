#!/usr/bin/env python3
"""The archive check must refuse an archive that is incomplete or altered.

Needs a real archive: set DINERO_RUST_ARCHIVE to one made by
`make_rust_source_archive.py make`. Each case alters a copy and expects
`verify` to fail for the stated reason. The passing case (a full offline build
of the untouched archive) is the `verify` step itself, run separately.
"""
import os
import pathlib
import subprocess
import sys
import tarfile
import tempfile
import unittest

TOOL = pathlib.Path(__file__).with_name("make_rust_source_archive.py")
ARCHIVE = os.environ.get("DINERO_RUST_ARCHIVE")
OWNED = (TOOL.parents[2] / "rust/owned_sources/dinero-shielded-stack.tar").is_file()


class AlteredArchive(unittest.TestCase):
    def setUp(self):
        if not ARCHIVE:
            self.fail("DINERO_RUST_ARCHIVE is not set; this test must not pass without an archive")
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir = pathlib.Path(self.tmp.name)
        with tarfile.open(ARCHIVE) as tar:
            tar.extractall(self.dir, filter="data")
        self.base = self.dir / "dinero-rust-sources"

    def verify(self):
        packed = self.dir / "altered.tar.gz"
        with tarfile.open(packed, "w:gz") as tar:
            tar.add(self.base, arcname="dinero-rust-sources")
        return subprocess.run([sys.executable, str(TOOL), "verify", str(packed)],
                              capture_output=True, text=True)

    def drop_from_listing(self, prefix):
        listing = self.base / "FILES.sha256"
        kept = [l for l in listing.read_text().splitlines() if f"  {prefix}" not in l]
        listing.write_text("\n".join(kept) + "\n")

    def orchard_dir(self):
        found = sorted((self.base / "vendor").glob("orchard-*"))
        self.assertEqual(len(found), 1, found)
        return found[0]

    def test_a_missing_package_fails_the_offline_build(self):
        # Remove the package AND its listing lines, so only the build can notice.
        orchard = self.orchard_dir()
        self.drop_from_listing(f"vendor/{orchard.name}/")
        subprocess.run(["rm", "-rf", str(orchard)], check=True)
        done = self.verify()
        self.assertNotEqual(done.returncode, 0, done.stdout)
        self.assertNotIn("Rust source archive: OK", done.stdout)
        self.assertIn("Dinero-owned source pin" if OWNED else "orchard", done.stderr)

    def test_an_edited_source_file_is_refused(self):
        target = self.orchard_dir() / "src" / "lib.rs"
        target.write_text(target.read_text() + "\n// edited\n")
        done = self.verify()
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("Dinero-owned source pin" if OWNED else "does not match FILES.sha256", done.stderr)

    def test_an_edited_file_with_a_matching_listing_is_refused_by_cargo(self):
        # Someone who edits a file and fixes our listing still meets cargo's
        # own per-file checksums, which come from the crates.io package.
        orchard = self.orchard_dir()
        target = orchard / "src" / "lib.rs"
        target.write_text(target.read_text() + "\n// edited\n")
        self.drop_from_listing(f"vendor/{orchard.name}/src/lib.rs")
        done = self.verify()
        self.assertNotEqual(done.returncode, 0, done.stdout)
        self.assertIn("Dinero-owned source pin" if OWNED else "checksum", done.stderr)

    def test_an_archive_for_other_lock_files_is_refused(self):
        lock = self.base / "locks" / "rust" / "orchard_backend" / "Cargo.lock"
        lock.write_text(lock.read_text() + "\n# other\n")
        self.drop_from_listing("locks/rust/orchard_backend/Cargo.lock")
        done = self.verify()
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("Dinero-owned source pin" if OWNED else "made for another", done.stderr)

    def test_a_wrong_recorded_checksum_is_refused(self):
        copy = self.dir / "copy.tar.gz"
        copy.write_bytes(pathlib.Path(ARCHIVE).read_bytes())
        (self.dir / "copy.tar.gz.sha256").write_text("0" * 64 + "  copy.tar.gz\n")
        done = subprocess.run([sys.executable, str(TOOL), "verify", str(copy)],
                              capture_output=True, text=True)
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("does not match its recorded sha256", done.stderr)


if __name__ == "__main__":
    unittest.main()
