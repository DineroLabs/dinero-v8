"""Exercise the release entry point with real annotated tags and divergent histories."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
WORKFLOWS = HERE.parents[2] / ".github/workflows"


class ReleasePaths(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

        def git(*args):
            return subprocess.check_output(["git", "-c", "user.name=CI", "-c", "user.email=ci@example.org",
                "-c", "commit.gpgsign=false", "-c", "tag.gpgSign=false", *args], cwd=self.root, text=True).strip()

        git("init", "-q", "-b", "release")
        manifest = self.root / "rust/orchard_backend/Cargo.toml"
        manifest.parent.mkdir(parents=True)
        manifest.touch()
        git("add", ".")
        git("commit", "-qm", "previous SDK")
        self.old = git("rev-parse", "HEAD")
        git("tag", "v8.2.8")
        git("commit", "--allow-empty", "-qm", "floor")
        self.floor = git("rev-parse", "HEAD")
        git("tag", "-a", "v8.2.9", "-m", "floor")
        git("commit", "--allow-empty", "-qm", "candidate")
        self.next = git("rev-parse", "HEAD")
        git("checkout", "-qb", "other", self.old)
        git("commit", "--allow-empty", "-qm", "unrelated candidate")
        self.other = git("rev-parse", "HEAD")
        gh = self.root / "gh"
        gh.write_text('#!/bin/sh\ncat "$TEST_RELEASES"\n')
        gh.chmod(0o755)

    def gate(self, source, mobile=False, floor=None, tag=None):
        releases = [dict(tag_name="v8.2.8", draft=False, prerelease=False, published_at="published")]
        if floor is not None:
            releases.append(dict(releases[0], tag_name="v8.2.9") | floor)
        index = self.root / "releases.json"
        index.write_text(json.dumps([releases]))
        args = [sys.executable, str(HERE / "release_gate.py"), source]
        if mobile:
            args += ["--mobile", "--prior-sdk", self.old]
        if tag:
            args += ["--event-tag", tag]
        env = dict(os.environ, GITHUB_OUTPUT=os.devnull, TEST_RELEASES=str(index),
                   PATH=str(self.root) + os.pathsep + os.environ["PATH"])
        return subprocess.run(args, cwd=self.root, env=env, text=True, capture_output=True)

    def test_core_and_mobile_respect_floor_and_history(self):
        for mobile in (False, True):
            for floor in (None, {"draft": True}, {"prerelease": True}, {"published_at": None}):
                r = self.gate(self.next, mobile, floor)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertIn("active=false", r.stdout)
            for source in (self.old, self.floor):
                r = self.gate(source, mobile, {})
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertIn("active=false", r.stdout)
            r = self.gate(self.other, mobile, {})
            self.assertNotEqual(r.returncode, 0)
            self.assertIn("does not descend", r.stderr)
            r = self.gate(self.next, mobile, {})
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("active=true", r.stdout)
            self.assertIn("prior=" + (self.old if mobile else self.floor), r.stdout)

    def test_tag_must_peel_to_the_packaged_commit(self):
        self.assertEqual(self.gate(self.floor, tag="v8.2.9").returncode, 0)
        r = self.gate(self.next, tag="v8.2.9")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("differs from the triggering release tag", r.stderr)

    def test_owned_sources_cannot_skip_the_first_funded_upgrade(self):
        def git(*args):
            return subprocess.check_output(["git", "-c", "user.name=CI", "-c", "user.email=ci@example.org",
                "-c", "commit.gpgsign=false", *args], cwd=self.root, text=True).strip()
        git("checkout", "-q", "release")
        bundle = self.root / "rust/owned_sources/dinero-shielded-stack.tar"
        bundle.parent.mkdir(parents=True)
        bundle.write_bytes(b"pinned owned source fixture")
        git("add", ".")
        git("commit", "-qm", "owned source candidate")
        owned = git("rev-parse", "HEAD")
        for floor in (None, {"draft": True}):
            result = self.gate(owned, floor=floor)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("previously published v8.2.9 baseline", result.stderr)
        accepted = self.gate(owned, floor={})
        self.assertEqual(accepted.returncode, 0, accepted.stderr)
        self.assertIn("active=true", accepted.stdout)

    def test_all_tag_packagers_consume_the_same_admitted_sha(self):
        dispatcher = (WORKFLOWS / "core-tag-release.yml").read_text()
        for name in ("linux", "macos", "windows"):
            workflow = (WORKFLOWS / (name + "-release.yml")).read_text()
            self.assertIn("  " + name + ":\n    needs: qualification\n", dispatcher)
            self.assertIn("uses: ./.github/workflows/" + name + "-release.yml", dispatcher)
            self.assertNotIn("\n  push:", workflow)
            self.assertIn("ref: ${{ needs.shielded-candidate.outputs.candidate || inputs.qualified_source }}", workflow)
        self.assertEqual(dispatcher.count("qualified_source: ${{ needs.qualification.outputs.candidate }}"), 3)

    def test_admission_outputs_a_sha_only_for_allowed_results(self):
        workflow = (WORKFLOWS / "shielded-stack-qualification.yml").read_text()
        script = workflow.split("\n  release-gate:\n", 1)[1].split("        run: |\n", 1)[1]
        for active, qualification, resolution, allowed in [
            ("true", "success", "success", True), ("false", "skipped", "success", True),
            ("true", "skipped", "success", False), ("true", "failure", "success", False),
            ("true", "cancelled", "success", False), ("false", "skipped", "failure", False),
        ]:
            with self.subTest(active=active, qualification=qualification, resolution=resolution):
                output = self.root / "output"
                output.write_text("")
                env = dict(os.environ, ACTIVE=active, RESOLUTION=resolution, QUALIFICATION=qualification,
                           CANDIDATE=self.next, GITHUB_OUTPUT=str(output))
                r = subprocess.run(["bash", "-e", "-c", script], env=env, capture_output=True)
                self.assertEqual(r.returncode == 0, allowed)
                self.assertEqual(output.read_text(), f"candidate={self.next}\n" if allowed else "")
