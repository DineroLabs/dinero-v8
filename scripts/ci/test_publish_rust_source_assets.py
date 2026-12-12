import hashlib
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from publish_rust_source_assets import ARCHIVE, attach


class ReleaseAssets(unittest.TestCase):
    def test_older_and_prerelease_tags_make_no_requests(self):
        with patch("publish_rust_source_assets.subprocess.check_output") as query:
            for tag in ("v8.2.8", "v8.2.8-r2", "v8.2.9-r0", "v8.2.9-rc.1", "not-a-tag"):
                attach(tag, Path("unused"))
            query.assert_not_called()

    def test_retries_complete_only_matching_assets(self):
        for tag in ("v8.2.9", "v8.2.9-r1", "v8.2.10-r12"):
            with self.subTest(tag=tag):
                self.check_retry(tag)

    def check_retry(self, tag):
        commit = "1" * 40
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "source-commit.txt").write_text(commit)
            (root / ARCHIVE).write_bytes(b"verified source")
            sha = hashlib.sha256((root / ARCHIVE).read_bytes()).hexdigest()
            (root / (ARCHIVE + ".sha256")).write_text(f"{sha}  {ARCHIVE}\n")
            assets = {ARCHIVE: "sha256:" + sha}
            release = dict(tag_name=tag, draft=False, prerelease=False, published_at="now")

            def query(args, **kwargs):
                if args[0] == "git":
                    return commit
                return json.dumps(dict(release, assets=[dict(name=k, digest=v) for k, v in assets.items()]))

            def upload(args, **kwargs):
                self.assertEqual(args[4:-2], [root / (ARCHIVE + ".sha256")])
                for p in args[4:-2]:
                    assets[p.name] = "sha256:" + hashlib.sha256(p.read_bytes()).hexdigest()

            with patch("publish_rust_source_assets.subprocess.check_output", side_effect=query), \
                    patch("publish_rust_source_assets.subprocess.run", side_effect=upload) as publish:
                attach(tag, root)
                attach(tag, root)
                self.assertEqual(publish.call_count, 1)
                assets[ARCHIVE] = "sha256:" + "0" * 64
                with self.assertRaisesRegex(ValueError, "existing release asset differs"):
                    attach(tag, root)
                self.assertEqual(publish.call_count, 1)


if __name__ == "__main__":
    unittest.main()
