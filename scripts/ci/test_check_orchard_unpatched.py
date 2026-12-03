#!/usr/bin/env python3
"""The check must pass on the tree and fail on every way back to a local copy."""
import pathlib
import shutil
import tempfile
import unittest

import check_orchard_unpatched as check


class Unpatched(unittest.TestCase):
    def setUp(self):
        self.dir = pathlib.Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.dir)
        for name in ("Cargo.toml", "Cargo.lock"):
            shutil.copy(check.BACKEND / name, self.dir / name)

    def edit(self, name, old, new):
        path = self.dir / name
        text = path.read_text()
        self.assertEqual(text.count(old), 1, f"{old!r} must occur once in {name}")
        path.write_text(text.replace(old, new))

    def test_the_tree_passes(self):
        self.assertEqual(check.problems(check.BACKEND), [])
        self.assertEqual(check.problems(self.dir), [])

    def test_a_patch_section_fails(self):
        with open(self.dir / "Cargo.toml", "a") as f:
            f.write('\n[patch.crates-io]\norchard = { path = "vendor/orchard" }\n')
        self.assertTrue(any("[patch]" in p for p in check.problems(self.dir)))

    def test_a_replace_section_fails(self):
        with open(self.dir / "Cargo.toml", "a") as f:
            f.write('\n[replace]\n"orchard:0.16.0" = { path = "vendor/orchard" }\n')
        self.assertTrue(any("[replace]" in p for p in check.problems(self.dir)))

    def test_a_path_or_git_dependency_fails(self):
        for how in ('path = "vendor/orchard"', 'git = "https://example.invalid/orchard"'):
            with self.subTest(how=how):
                shutil.copy(check.BACKEND / "Cargo.toml", self.dir / "Cargo.toml")
                self.edit("Cargo.toml", 'orchard = { version = "=0.16.0", features = ["zeroize"] }',
                          'orchard = { version = "=0.16.0", %s, features = ["zeroize"] }' % how)
                self.assertTrue(check.problems(self.dir))

    def test_another_version_fails(self):
        self.edit("Cargo.toml", 'orchard = { version = "=0.16.0"', 'orchard = { version = "=0.16.1"')
        self.assertTrue(any("pins orchard" in p for p in check.problems(self.dir)))

    def test_a_vendored_copy_fails(self):
        (self.dir / "vendor" / "orchard").mkdir(parents=True)
        (self.dir / "vendor" / "orchard" / "lib.rs").write_text("")
        self.assertTrue(any("vendor" in p for p in check.problems(self.dir)))

    def test_a_lock_entry_without_registry_source_fails(self):
        self.edit("Cargo.lock", 'name = "orchard"\nversion = "0.16.0"\nsource = "%s"\n' % check.REGISTRY,
                  'name = "orchard"\nversion = "0.16.0"\n')
        self.assertTrue(any("registry" in p for p in check.problems(self.dir)))

    def test_another_checksum_fails(self):
        self.edit("Cargo.lock", check.PINNED_CHECKSUM, "0" * 64)
        self.assertTrue(any("checksum" in p for p in check.problems(self.dir)))

    def test_a_second_orchard_entry_fails(self):
        with open(self.dir / "Cargo.lock", "a") as f:
            f.write('\n[[package]]\nname = "orchard"\nversion = "0.15.0"\nsource = "%s"\nchecksum = "%s"\n'
                    % (check.REGISTRY, "1" * 64))
        self.assertTrue(any("times" in p for p in check.problems(self.dir)))


if __name__ == "__main__":
    unittest.main()
