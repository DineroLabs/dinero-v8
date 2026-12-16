import json
from pathlib import Path
import subprocess
import sys
import unittest

from release_gate import decisions
from mobile_pins import ios_pin

class ReleaseGate(unittest.TestCase):
    def test_orchard_reads_the_first_stable_floor_across_github_pages(self):
        first = "2027-01-04T12:00:00Z"
        later = "2027-01-05T12:00:00Z"
        repack = dict(tag_name="v8.2.9-r1", published_at=first, draft=False, prerelease=False)
        excluded = [repack | change for change in (
            dict(tag_name="v8.2.8"), dict(tag_name="v8.2.10"), dict(tag_name="v8.2.9-rc.1"),
            dict(tag_name="v8.2.9-r0"), dict(tag_name="v8.2.9-r01"), dict(draft=True),
            dict(prerelease=True), dict(published_at=None))]
        stable = repack | dict(tag_name="v8.2.9", published_at=later)
        script = Path(__file__).with_name("release_policy.py")
        for pages, expected in (([excluded], ""), ([excluded, [stable]], later),
                                ([excluded, [repack]], first), ([[stable], excluded, [repack]], first)):
            with self.subTest(expected=expected):
                output = subprocess.check_output([sys.executable, script], input=json.dumps(pages), text=True)
                self.assertEqual(output, "published_at=" + expected + "\n")

    def test_funding_release(self):
        def release(n, **flags):
            return dict(dict(tag_name=f"v8.2.{n}", draft=False, prerelease=False, published_at="published"), **flags)
        peel = lambda tag: int(tag.rsplit(".", 1)[1])
        ancestor = lambda x, y: x < y and x != 13
        for floor in ([], [release(9, draft=True)], [release(9, prerelease=True)], [release(9, published_at=None)]):
            self.assertIsNone(decisions([release(8), *floor], 12, peel, ancestor))
        self.assertIsNone(decisions([release(8), release(9)], 9, peel, ancestor))
        self.assertEqual(decisions([release(9), release(10), release(13), release(11, prerelease=True)],
                                   14, peel, ancestor), ("v8.2.10", 10))

    def test_ios_uses_nodecore_section_and_actual_build(self):
        base, receipt = "a"*40, "b"*40
        self.assertEqual(ios_pin(f"## NodeCore v1\nBuilt from `{base}` plus the\nSDK receipt-only commit `{receipt}`.\n"), receipt)
        self.assertEqual(ios_pin(f"## ProverKit\n- build commit: dinero-v8 `{base}`\n\n## NodeCore.xcframework\n- build commit: dinero-v8 `{receipt}`"), receipt)
        with self.assertRaises(ValueError):
            ios_pin(f"## Another library\n- build commit: dinero-v8 `{base}`")

if __name__ == "__main__":
    unittest.main()
