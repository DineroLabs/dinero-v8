import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from mobile_build import stage_release_sdk
from stack import digest


class ReleaseSDK(unittest.TestCase):
    def test_only_strip_the_android_delivery_copy_before_hashing(self):
        for platform, abi in (("android-arm64", "arm64-v8a"), ("android-x86_64", "x86_64"),
                              ("ios-device", None), ("ios-simulator", None)):
            with self.subTest(platform=platform), tempfile.TemporaryDirectory() as d:
                src = Path(d) / ("libnodecore_ffi.so" if abi else "libnodecore.a")
                src.write_bytes(b"binary with symbols")
                out = Path(d) / "out"
                out.mkdir()
                target = out / src.name
                m = dict(platform=platform, sha256=digest(src))
                with patch("mobile_build.strip_and_check", side_effect=lambda p, *_: p.write_bytes(b"release")) as strip:
                    stage_release_sdk(src, m, out, platform, "tools")
                receipt = json.loads((out / "nodecore-sdk.manifest.json").read_text())
                self.assertEqual(digest(src), m["sha256"])
                self.assertEqual(digest(target), receipt["sha256"])
                if abi:
                    strip.assert_called_once_with(target, abi, "tools")
                    self.assertEqual(receipt["unstripped_sha256"], digest(src))
                    self.assertNotEqual(receipt["sha256"], digest(src))
                else:
                    strip.assert_not_called()
                    self.assertEqual(receipt, m)

    def test_reject_different_input_before_staging(self):
        with tempfile.TemporaryDirectory() as d:
            src = Path(d) / "libnodecore_ffi.so"
            src.write_bytes(b"changed")
            with self.assertRaisesRegex(ValueError, "receipt"):
                stage_release_sdk(src, dict(sha256="0" * 64), Path(d), "android-arm64")


class ShippingGraph(unittest.TestCase):
    def test_selected_graph_preserves_tracked_files_and_checks_cleanliness(self):
        from argparse import Namespace
        import native_build

        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            source = root / "core"
            backend = source / native_build.BACKEND
            backend.mkdir(parents=True)
            (backend / "rust-toolchain.toml").write_text('[toolchain]\nchannel="1.91.1"\n')
            lock = backend / "Cargo.lock"
            lock.write_bytes(b"release")
            bundle = source / "rust/owned_sources/dinero-shielded-stack.tar"
            bundle.parent.mkdir()
            bundle.write_bytes(b"owned")
            args = Namespace(source=source, work=root / "clean", archive=bundle, variant="vendored")
            pins = dict(vendored_lock_sha256=digest(lock), vendored_archive_sha256=digest(bundle))
            with patch.dict(native_build.PIN, pins), patch("native_build.prepare") as rewrite, \
                    patch("native_build.subprocess.run") as check, \
                    patch("native_build.subprocess.check_output", side_effect=[b"", b" M Cargo.toml"]):
                env = native_build.stage(args)
                rewrite.assert_not_called()
                check.assert_called_once()
                self.assertNotIn("DINERO_SHIELDED_QUALIFICATION", env)
                self.assertEqual(env["CARGO_NET_OFFLINE"], "true")
                self.assertEqual(list(Path(env["CARGO_HOME"]).iterdir()), [])
                args.work = root / "dirty"
                with self.assertRaisesRegex(ValueError, "local changes"):
                    native_build.stage(args)
