"""Exercise tag-time release asset readiness without GitHub access."""

from contextlib import redirect_stderr, redirect_stdout
import io
import json
from pathlib import Path
import subprocess
import sys
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "packaging/snapshot"))
import wait_release_assets as target


WORKFLOW = ROOT / ".github/workflows/windows-release.yml"
NAMES = target.REQUIRED


class WaitReleaseAssetsTests(unittest.TestCase):
    def test_full_v6_groups_match_the_installer_catalog(self):
        catalog = json.loads((ROOT / "packaging/snapshot/desktop-inputs-candidate.json").read_text())
        expected = []
        for entry in [catalog["primary"], *catalog["fallbacks"]]:
            if entry["format_version"] != 6:
                continue
            name = entry["filename"]
            expected.extend([name, name + ".manifest.json", name + ".publisher.manifest.json",
                             name + ".publisher.manifest.sig",
                             f"SHA256SUMS-assumeutxo-{entry['height']}"])
        self.assertEqual(NAMES, tuple(expected))

    @staticmethod
    def uploaded(names):
        return [{"name": name, "size": 1, "state": "uploaded"} for name in names]

    def run_wait(self, sequence, *, timeout=0.5):
        calls = []

        def fake_gh(argv, **kwargs):
            calls.append((argv, kwargs))
            item = sequence[min(len(calls) - 1, len(sequence) - 1)]
            if item == "error":
                return subprocess.CompletedProcess(argv, 1, "", "release not found yet")
            return subprocess.CompletedProcess(argv, 0, json.dumps({"assets": item}), "")

        stdout, stderr = io.StringIO(), io.StringIO()
        with mock.patch.object(target.subprocess, "run", side_effect=fake_gh):
            with redirect_stdout(stdout), redirect_stderr(stderr):
                success = target.wait("v8.2.3", "DineroLabs/dinero-v8", timeout, 0.01)
        for argv, kwargs in calls:
            self.assertEqual(argv, ["gh", "release", "view", "v8.2.3", "--repo",
                                    "DineroLabs/dinero-v8", "--json", "assets"])
            self.assertTrue(kwargs["timeout"] > 0)
        return success, len(calls), stdout.getvalue(), stderr.getvalue()

    def test_waits_for_all_pinned_uploaded_nonempty_assets(self):
        not_uploaded = self.uploaded(NAMES[:-1]) + [
            {"name": NAMES[-1], "size": 1, "state": "new"}]
        empty = self.uploaded(NAMES[:-1]) + [
            {"name": NAMES[-1], "size": 0, "state": "uploaded"}]
        success, calls, stdout, stderr = self.run_wait([
            "error", not_uploaded, empty, self.uploaded(NAMES)])
        self.assertTrue(success, stderr)
        self.assertGreaterEqual(calls, 4)
        self.assertIn(f"{len(NAMES)} full-v6 release assets ready", stdout)

    def test_times_out_with_exact_missing_asset(self):
        success, calls, _, stderr = self.run_wait([
            self.uploaded(NAMES[:-1])], timeout=0.04)
        self.assertFalse(success)
        self.assertGreaterEqual(calls, 1)
        self.assertIn(NAMES[-1], stderr)

    def test_workflow_runs_test_and_fetches_pinned_primary_directly(self):
        source = WORKFLOW.read_text()
        self.assertIn("python -B packaging/snapshot/test_wait_release_assets.py -v", source)
        fetch_step = source.index("- name: Fetch full-v6 primary and exact recovery bases")
        pinned_url = source.index("v8211/h209630-43827491/snapshot.dat", fetch_step)
        primary = source.index("python packaging/snapshot/fetch_desktop_primary.py", pinned_url)
        fallback = source.index("--fallback-height 206275", primary)
        self.assertLess(fetch_step, pinned_url)
        self.assertLess(pinned_url, primary)
        self.assertLess(primary, fallback)
        self.assertIn('--payload-url "$SNAPSHOT_PAYLOAD_URL"', source[primary:fallback])
        self.assertNotIn("python packaging/snapshot/wait_release_assets.py", source)


if __name__ == "__main__":
    unittest.main()
