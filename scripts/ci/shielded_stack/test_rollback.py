import unittest

from seal import verify_rollback


class RollbackTest(unittest.TestCase):
    def test_core_requires_same_binary(self):
        hashes = {"prior": "a" * 64, "rollback": "a" * 64}
        verify_rollback({"binaries": hashes}, "core", "vendored", "old", "new")
        hashes["rollback"] = "b" * 64
        with self.assertRaises(ValueError):
            verify_rollback({"binaries": hashes}, "core", "vendored", "old", "new")

    def test_mobile_requires_original_sdk_and_driver(self):
        old = dict(variant="prior", source="old", sdk_sha256="a", regtest_binaries={"driver": "d"})
        for platform in ("ios", "android"):
            for stack in ("upstream", "vendored"):
                new = dict(variant=stack, source="new")
                def check(rollback):
                    verify_rollback({"builds": [old, new, rollback]}, platform, stack, "old", "new")
                check(old.copy())
                for wrong in (dict(new, variant="upstream"), dict(old, sdk_sha256="b"),
                              dict(old, source="new"), dict(old, regtest_binaries={"driver": "e"})):
                    with self.assertRaises(ValueError):
                        check(wrong)
