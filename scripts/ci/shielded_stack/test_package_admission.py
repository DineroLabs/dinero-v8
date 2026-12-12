import copy
import hashlib
import io
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch
import zipfile

import package_admission as admission
from release_gate import decisions
from release_policy import archive_eligible, version

class PackageTests(unittest.TestCase):
    def test_numeric_repack_floor_and_funding(self):
        tags = {"v8.2.8": 1, "v8.2.9-r1": 2, "v8.2.10-r2": 3, "v8.2.10-r10": 4}
        def release(tag, **flags):
            return dict(dict(tag_name=tag, published_at="published", draft=False, prerelease=False), **flags)
        stable = [release(tag) for tag in tags]
        self.assertTrue(archive_eligible("v8.2.9-r1"))
        for bad in ("v8.2.8-r8", "v8.2.9-r0", "v8.2.9-rc1", "v8.2.9-r01", "v8.2.9-r1-extra",
                    "v08.2.9", "v8.02.9", "v8.2.09"):
            self.assertFalse(archive_eligible(bad), bad)
        for flags in (dict(draft=True), dict(prerelease=True), dict(published_at=None)):
            self.assertIsNone(decisions([release("v8.2.9-r1", **flags)], 5, tags.__getitem__, int.__lt__))
        self.assertIsNone(decisions(stable, 2, tags.__getitem__, int.__lt__))
        self.assertEqual(decisions(stable, 5, tags.__getitem__, int.__lt__), ("v8.2.10-r10", 4))
        self.assertLess(version("v8.2.10-r9"), version("v8.2.10-r10"))

    def test_manual_source_contracts(self):
        sha = "a" * 40
        for mode in ("linux", "desktop", "macos-desktop"):
            with self.assertRaises(ValueError):
                admission.source(mode, "", "", "", sha)
        for mode in ("macos", "windows"):
            self.assertEqual(admission.source(mode, "", "", "", sha), sha)
        self.assertEqual(admission.source("desktop", sha, "", "", sha), sha)
        self.assertEqual(admission.source("linux", "", "", "v8.2.10-r2", sha), "refs/tags/v8.2.10-r2")
        for args in ((sha, "v8.2.10", ""), (sha, "", "v8.2.10"), ("abc", "", ""),
                     ("", "branch", ""), ("", "v8.2.10", "v8.2.11")):
            with self.assertRaises(ValueError):
                admission.source("desktop", *args, sha)

    def test_both_desktop_packagers_resolve_the_named_tag_in_a_shallow_checkout(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            def git(*args, cwd=root):
                return subprocess.check_output(["git", "-c", "user.name=CI", "-c", "user.email=ci@example.org",
                    "-c", "commit.gpgsign=false", "-c", "tag.gpgSign=false", *args], cwd=cwd, text=True).strip()
            git("init", "-q")
            git("commit", "--allow-empty", "-qm", "tagged")
            good = git("rev-parse", "HEAD")
            git("tag", "-a", "v8.2.10", "-m", "tagged")
            git("tag", "v8.2.10-r1")
            git("commit", "--allow-empty", "-qm", "other")
            git("tag", "v8.2.11")
            source = root / "shallow"
            source.mkdir()
            git("init", "-q", cwd=source)
            git("remote", "add", "origin", root.as_uri(), cwd=source)
            git("fetch", "--quiet", "--no-tags", "--depth=1", "origin", good, cwd=source)
            git("checkout", "--quiet", "FETCH_HEAD", cwd=source)
            self.assertEqual(git("tag", cwd=source), "")
            script = Path(admission.__file__).resolve()
            def provenance(tag="", sha=""):
                return subprocess.run([os.sys.executable, script, "provenance"], cwd=source, capture_output=True,
                    env=dict(os.environ, ADMITTED=good, RELEASE_TAG_INPUT=tag, CANDIDATE_SOURCE=sha)).returncode
            self.assertEqual(provenance(sha=good), 0)
            self.assertEqual(provenance("v8.2.10"), 0)
            self.assertEqual(provenance("v8.2.10-r1"), 0)
            self.assertNotEqual(provenance("v8.2.11"), 0)
            self.assertNotEqual(provenance("v8.2.12"), 0)

    def test_recovery_requires_a_trusted_successful_attempt_and_current_digest_bound_inputs(self):
        head, candidate, prior = ("a"*40, "b"*40, "c"*40)
        repo = {"full_name": admission.REPO}
        tag, run_id, attempt = "v8.2.10-r1", 10, 2
        run = dict(path=".github/workflows/core-tag-release.yml", event="push", head_sha=head, head_branch=tag,
                   id=run_id, run_attempt=attempt, status="completed", head_repository=repo, repository=repo)
        q = dict(caller=admission.REPO, caller_commit=head, candidate=candidate, harness=head, prior=prior,
                 previous_core_tag=tag, previous_app_tag=None, vendored=admission.PIN)
        record = dict(qualification=q, run_id=run_id, attempt=attempt, evidence=admission.IMAGE + "1"*64)
        zipdata = io.BytesIO()
        with zipfile.ZipFile(zipdata, "w") as archive:
            archive.writestr("admission.json", json.dumps(record))
        raw = zipdata.getvalue()
        art = dict(id=3, name="core-qualification-2", size_in_bytes=len(raw), expired=False,
                   digest="sha256:" + hashlib.sha256(raw).hexdigest())
        jobs = [dict(name="qualification / " + name, conclusion="success") for name in ("qualify", "release-gate")]
        def api(path, paginated=False):
            if "/jobs?" in path:
                return [{"jobs": jobs}]
            if "/artifacts?" in path:
                return [{"artifacts": [art]}]
            return run
        with patch.object(admission, "api", side_effect=api), patch.object(admission, "git", return_value=head), \
             patch.object(subprocess, "check_output", side_effect=lambda args: raw if args[-1].endswith("zip")
                          else b'{"default_branch":"dinero-main"}'):
            def verify():
                return admission.verify("10/2", candidate, prior, tag, head)
            self.assertEqual(verify(), record["evidence"])
            for target, changes in ((run, {"event":"pull_request"}), (run, {"head_sha":candidate}),
                                    (run, {"head_repository":{"full_name":"other/repo"}}), (run, {"run_attempt":1}),
                                    (jobs[0], {"conclusion":"skipped"}), (jobs[1], {"conclusion":"failure"}),
                                    (art, {"expired":True}), (art, {"digest":"bad"})):
                with self.subTest(changes=changes), patch.dict(target, changes), self.assertRaises(ValueError):
                    verify()
        for key in ("caller", "caller_commit", "candidate", "harness", "prior", "previous_core_tag", "vendored"):
            changed = copy.deepcopy(record)
            changed["qualification"][key] = "different"
            with self.subTest(key=key), self.assertRaises(ValueError):
                admission.validate(changed, run_id, attempt, candidate, prior, tag, head)

    def test_relevant_same_repository_prs_run_wallets(self):
        workflows = Path(__file__).resolve().parents[3] / ".github/workflows"
        rehearsal = (workflows / "shielded-wallet-rehearsal.yml").read_text()
        self.assertIn("github.event.pull_request.head.repo.full_name == github.repository", rehearsal)
        self.assertNotIn("github.head_ref", rehearsal)
        self.assertIn("uses: ./.github/workflows/shielded-wallet-tests.yml", rehearsal)
        for name in ("linux-release", "macos-release", "windows-release", "desktop-release", "macos-desktop-candidate"):
            contents = (workflows / (name + ".yml")).read_text()
            self.assertIn("uses: ./.github/workflows/manual-package-admission.yml", contents)
            self.assertNotIn("uses: ./.github/workflows/shielded-stack-qualification.yml", contents)
