import unittest
from release_gate import baseline_control, FIRST_APPS, MOBILE_FLOOR, PRE_ORCHARD


class FirstMobileRelease(unittest.TestCase):
    def test_only_the_initial_upstream_baseline_can_run_a_control(self):
        release = dict(tag_name="v8.2.9", draft=False, prerelease=False, published_at="published")
        tags = {"v8.2.9": MOBILE_FLOOR, "v8.1.9": PRE_ORCHARD}
        for repo, tag in FIRST_APPS.items():
            args = dict(releases=[release], candidate=MOBILE_FLOOR, old=PRE_ORCHARD,
                        caller=repo, app=tag, peel=tags.__getitem__)
            self.assertTrue(baseline_control(**args))
            self.assertFalse(baseline_control(**dict(args, candidate="f" * 40)))
            for changed in (dict(releases=[]), dict(releases=[dict(release, draft=True)]),
                            dict(caller="DineroLabs/dinero-v8"), dict(app="some-other-app"),
                            dict(old=MOBILE_FLOOR), dict(peel=lambda tag: "e" * 40)):
                with self.assertRaises(ValueError):
                    baseline_control(**dict(args, **changed))
