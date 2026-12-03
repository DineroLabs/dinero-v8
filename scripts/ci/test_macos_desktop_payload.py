#!/usr/bin/env python3
import pathlib
import shutil
import tempfile
import unittest
from unittest.mock import patch
from check_macos_desktop_payload import APP_TOOLS, MINER_SOURCES, check, record_pre_sign


class MacPayload(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.stage = pathlib.Path(temp.name)
        for tool in APP_TOOLS:
            self.write(self.stage / 'dinero-qt.app/Contents/MacOS' / tool)
        self.wallet_cli = self.stage / 'dinero-wallet-cli'
        self.write(self.wallet_cli)
        mock = patch('check_macos_desktop_payload.subprocess.check_output', return_value='x86_64\n')
        self.lipo = mock.start()
        self.addCleanup(mock.stop)

    def write(self, path):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('test fixture')
        path.chmod(0o755)

    def test_sidecar_wallet_cli_is_valid_without_app_copy(self):
        self.assertFalse((self.stage / 'dinero-qt.app/Contents/MacOS/dinero-wallet-cli').exists())
        check(self.stage, 'x86_64')
        self.assertEqual(self.lipo.call_count, len(APP_TOOLS) + 1)

    def test_missing_nonexecutable_or_wrong_arch_refused(self):
        self.wallet_cli.chmod(0o644)
        with self.assertRaisesRegex(ValueError, 'missing executable'):
            check(self.stage, 'x86_64')
        self.wallet_cli.unlink()
        with self.assertRaisesRegex(ValueError, 'missing executable'):
            check(self.stage, 'x86_64')
        self.write(self.wallet_cli)
        self.lipo.return_value = 'arm64\n'
        with self.assertRaisesRegex(ValueError, 'expected native'):
            check(self.stage, 'x86_64')

    def test_missing_bundled_miner_refused(self):
        (self.stage / 'dinero-qt.app/Contents/MacOS/dinero-sv2-gpu-miner').unlink()
        with self.assertRaisesRegex(ValueError, 'dinero-sv2-gpu-miner'):
            check(self.stage, 'x86_64')

    def test_miner_receipts_survive_bundle_signing_and_reject_changed_stage(self):
        core = self.stage / 'build'
        sv2 = self.stage / 'sv2'
        app_bundle = self.stage / 'dinero-qt.app'
        for name, (origin, relative) in MINER_SOURCES.items():
            source = (core if origin == 'core' else sv2) / relative
            app_macos = app_bundle / 'Contents/MacOS' / name
            app_resources = app_bundle / 'Contents/Resources' / name
            self.write(source)
            self.write(app_resources)
            for path in (source, app_macos, app_resources):
                path.write_text(name)
        record_pre_sign(app_bundle, core, sv2)
        qualified_app = core / 'bin/dinero-qt.app'
        shutil.copytree(app_bundle, qualified_app)
        # Codesign and rpath rewriting change bundled bytes, not build outputs.
        for name in MINER_SOURCES:
            for folder in ('MacOS', 'Resources'):
                signed = f'signed {folder} {name}'
                (qualified_app / 'Contents' / folder / name).write_text(signed)
                (app_bundle / 'Contents' / folder / name).write_text(signed)
        check(self.stage, 'x86_64', core, sv2)

        (app_bundle / 'Contents/MacOS/dinero-sv2-miner').write_text('old miner')
        with self.assertRaisesRegex(ValueError, 'sha256 mismatch against qualified app'):
            check(self.stage, 'x86_64', core, sv2)

    def test_pre_sign_mismatch_or_stale_receipt_is_refused(self):
        core = self.stage / 'build'
        sv2 = self.stage / 'sv2'
        app_bundle = self.stage / 'dinero-qt.app'
        for name, (origin, relative) in MINER_SOURCES.items():
            source = (core if origin == 'core' else sv2) / relative
            self.write(source)
            source.write_text(name)
            self.write(app_bundle / 'Contents/Resources' / name)
            for folder in ('MacOS', 'Resources'):
                (app_bundle / 'Contents' / folder / name).write_text(name)
        (app_bundle / 'Contents/Resources/dinero-miner').write_text('wrong build')
        with self.assertRaisesRegex(ValueError, 'pre-sign miner differs'):
            record_pre_sign(app_bundle, core, sv2)

        (app_bundle / 'Contents/Resources/dinero-miner').write_text('dinero-miner')
        record_pre_sign(app_bundle, core, sv2)
        shutil.copytree(app_bundle, core / 'bin/dinero-qt.app')
        (core / 'dinero-miner').write_text('new build')
        with self.assertRaisesRegex(ValueError, 'pre-sign miner build receipt differs'):
            check(self.stage, 'x86_64', core, sv2)


if __name__ == '__main__':
    unittest.main()
