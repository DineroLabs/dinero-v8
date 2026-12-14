import pathlib
import tempfile
import unittest

from check_windows_miner_payload import MINER_SOURCES, check


class WindowsMinerPayload(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = pathlib.Path(temporary.name)
        self.stage = root / "stage"
        self.core = root / "core"
        self.sv2 = root / "sv2"
        self.installed = root / "installed"
        for name, (origin, relative) in MINER_SOURCES.items():
            payload = name.encode("ascii")
            for path in (
                self.stage / name,
                (self.core if origin == "core" else self.sv2) / relative,
                self.installed / name,
            ):
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(payload)

    def test_stage_matches_exact_build_and_installed_bytes(self):
        check(self.stage, self.core, self.sv2, self.installed)

    def test_stale_sv2_miner_and_missing_solo_miner_refused(self):
        (self.stage / "dinero-sv2-miner.exe").write_bytes(b"old")
        with self.assertRaisesRegex(ValueError, "differs from qualified build output"):
            check(self.stage, self.core, self.sv2)
        (self.stage / "dinero-sv2-miner.exe").write_bytes(b"dinero-sv2-miner.exe")
        (self.installed / "dinero-solo-miner.exe").unlink()
        with self.assertRaisesRegex(ValueError, "missing ordinary miner"):
            check(self.stage, installed_dir=self.installed)

    def test_signed_stage_change_must_match_installed_copy(self):
        (self.stage / "dinero-miner.exe").write_bytes(b"signed bytes")
        with self.assertRaisesRegex(ValueError, "differs from signed installer stage"):
            check(self.stage, installed_dir=self.installed)


if __name__ == "__main__":
    unittest.main()
