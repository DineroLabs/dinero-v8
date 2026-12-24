"""The previous release is rebuilt from the dependency graph that release shipped with."""
from argparse import Namespace
import io
from pathlib import Path
import tarfile
import tempfile
import unittest
from unittest.mock import patch

import native_build
from stack import REGISTRY, digest

PROJECTS = (native_build.BACKEND, Path("rust/zcash_swap"), Path("third_party/bulletproofs_ffi"))
OWNED_LOCK = b'[[package]]\nname = "orchard"\nversion = "0.16.0"\n'
STOCK_LOCK = OWNED_LOCK + b'source = "registry+https://github.com/rust-lang/crates.io-index"\n'


def add(tar, name, data):
    info = tarfile.TarInfo(name)
    info.size = len(data)
    tar.addfile(info, io.BytesIO(data))


def published_archive(path):
    """The release asset: stock registry crates and the stock form of each lock."""
    with tarfile.open(path, "w:gz") as tar:
        for project in PROJECTS:
            add(tar, f"dinero-rust-sources/locks/{project}/Cargo.lock", STOCK_LOCK)
    return path


def release(root, *, owned, carried=None):
    """A release checkout. From v8.2.10 its locks select Dinero-owned Orchard and Halo 2."""
    source = root / "core"
    for project in PROJECTS:
        (source / project).mkdir(parents=True)
        (source / project / "Cargo.lock").write_bytes(OWNED_LOCK if owned else STOCK_LOCK)
    (source / native_build.BACKEND / "rust-toolchain.toml").write_text('[toolchain]\nchannel="1.91.1"\n')
    archive = published_archive(root / REGISTRY)
    if owned:
        bundle = source / "rust/owned_sources/dinero-shielded-stack.tar"
        bundle.parent.mkdir()
        with tarfile.open(bundle, "w") as tar:
            add(tar, REGISTRY, archive.read_bytes() if carried is None else carried)
    return source, archive


class PriorRelease(unittest.TestCase):
    def stage(self, root, source, archive, *, sha256=None, status=b""):
        args = Namespace(source=source, work=root / "work", archive=archive, variant="prior",
                         sha256=sha256 or digest(archive))
        with patch("native_build.subprocess.run") as check, \
                patch("native_build.subprocess.check_output", return_value=status):
            return native_build.stage(args), check

    def test_owned_source_release_builds_from_its_own_checked_graph(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            source, archive = release(root, owned=True)
            env, check = self.stage(root, source, archive)
            check.assert_called_once()
            command = check.call_args.args[0]
            self.assertEqual(command[-1], source.resolve() / "scripts/ci/check_owned_rust_sources.py")
            self.assertEqual(check.call_args.kwargs["cwd"], source.resolve())
            self.assertIs(check.call_args.kwargs["check"], True)
            # The release's own CMake step materializes the owned sources.
            self.assertNotIn("DINERO_SHIELDED_QUALIFICATION", env)
            self.assertEqual(env["CARGO_NET_OFFLINE"], "true")
            self.assertEqual(list(Path(env["CARGO_HOME"]).iterdir()), [])
            self.assertFalse((root / "work/dinero-rust-sources").exists())

    def test_owned_source_release_must_carry_its_published_archive(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            source, archive = release(root, owned=True, carried=b"another archive")
            with self.assertRaisesRegex(ValueError, "does not carry its published archive"):
                self.stage(root, source, archive)

    def test_owned_source_release_rejects_a_different_download(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            source, archive = release(root, owned=True)
            with self.assertRaisesRegex(ValueError, "expected SHA-256"):
                self.stage(root, source, archive, sha256="0" * 64)

    def test_owned_source_release_rejects_local_changes(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            source, archive = release(root, owned=True)
            with self.assertRaisesRegex(ValueError, "local changes"):
                self.stage(root, source, archive, status=b" M rust/orchard_backend/Cargo.lock")

    def test_stock_release_still_builds_from_the_published_archive(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            source, archive = release(root, owned=False)
            env, check = self.stage(root, source, archive)
            check.assert_not_called()
            self.assertEqual(env["DINERO_SHIELDED_QUALIFICATION"], "1")
            self.assertTrue((root / "work/dinero-rust-sources/locks").is_dir())
            self.assertIn("replace-with", (root / "work/cargo-home/config.toml").read_text())

    def test_stock_release_rejects_an_archive_with_other_locks(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            source, archive = release(root, owned=False)
            (source / native_build.BACKEND / "Cargo.lock").write_bytes(OWNED_LOCK)
            with self.assertRaisesRegex(ValueError, "published archive does not match"):
                self.stage(root, source, archive)


if __name__ == "__main__":
    unittest.main()
