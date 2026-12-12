import unittest

from release_gate import decisions
from mobile_pins import ios_pin

class ReleaseGate(unittest.TestCase):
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
