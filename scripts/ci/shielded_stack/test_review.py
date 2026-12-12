"""Exercise the release receipt with GitHub-shaped review and comment records."""
import base64
import contextlib
import hashlib
import io
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import review


class OrchardApproval(unittest.TestCase):
    def setUp(self):
        rule = review.PIN["owner_review"]
        self.head = rule["head"]
        self.rev = review.PIN["revision"]
        self.url = "https://github.com/DineroLabs/orchard/pull/1"
        self.pr = dict(number=1, html_url=self.url, head={"sha": self.head}, base={"ref": rule["base"]},
                       merged_at="2026-12-03T00:00:00Z", user={"login": "owner"})
        self.owner = dict(id=rule["owner_user_id"], login="owner", type="User")
        report_body = "Independent AI review of the two patches. No blocking findings.\n"
        self.enterContext(patch.dict(rule, body_sha256=hashlib.sha256(report_body.encode()).hexdigest()))
        self.report = self.comment(rule["comment_id"], report_body, "2026-12-01T00:00:00Z")
        # Exercise real OpenSSL verification on an isolated test identity and synthetic report.
        tmp = self.enterContext(tempfile.TemporaryDirectory())
        key = Path(tmp) / "fixture.pem"
        public = Path(tmp) / "fixture.pub"
        subprocess.run(["openssl", "genpkey", "-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:P-256",
                        "-out", key], check=True, capture_output=True)
        subprocess.run(["openssl", "pkey", "-in", key, "-pubout", "-out", public], check=True)
        self.enterContext(patch.object(review, "OWNER_KEY", public))
        payload = review.owner_payload()
        sig = subprocess.check_output(["openssl", "dgst", "-sha256", "-sign", key], input=payload.encode())
        self.approval = self.comment(rule["comment_id"] + 1,
                                     payload + review.SIGNATURE_PREFIX + base64.b64encode(sig).decode(),
                                     "2026-12-02T00:00:00Z")
        self.comments = [self.report, self.approval]
        self.reviews = []
        self.enterContext(patch.object(review, "pages", side_effect={
            f"commits/{self.rev}/pulls": [self.pr],
            "pulls/1/reviews": self.reviews,
            "issues/1/comments": self.comments,
        }.__getitem__))
        self.relation = {"behind_by": 0}
        self.enterContext(patch.object(review, "get", side_effect={
            "pulls/1": self.pr, f"compare/{self.rev}...{self.head}": self.relation,
        }.__getitem__))
        self.trees = {self.head: ("src", "bundle"), self.rev: ("src", "bundle")}
        self.enterContext(patch.object(review, "patch_trees", side_effect=self.trees.__getitem__))

    def comment(self, number, body, timestamp):
        return dict(id=number, html_url=f"{self.url}#issuecomment-{number}",
                    body=body, user=self.owner, created_at=timestamp, updated_at=timestamp,
                    author_association="MEMBER", performed_via_github_app=None)

    def denied(self):
        with self.assertRaisesRegex(SystemExit, "merged PR with exact-revision approval"):
            review.release_receipt()

    def test_owner_receipt_retains_both_records_and_both_revisions(self):
        result = review.release_receipt()
        self.assertEqual((result["revision"], result["reviewed_commit"]), (self.rev, self.head))
        self.assertEqual(result["method"], "hardware_owner_signature_and_recorded_ai_review")
        for name, comment in (("recorded_review", self.report), ("owner_attestation", self.approval)):
            self.assertEqual(result[name]["html_url"], comment["html_url"])
            self.assertEqual(result[name]["body"], comment["body"])
        self.assertEqual(result["recorded_review"]["reviewer"], "Claude (AI)")

    def test_both_distinct_comments_are_required(self):
        for comments in ([], [self.report], [self.approval]):
            with self.subTest(comments=comments):
                self.comments[:] = comments
                self.denied()

    def test_attestation_requires_personal_account_exact_text_and_timing(self):
        body = self.approval["body"]
        for changes in (dict(user=dict(self.owner, id=42)), dict(user=dict(self.owner, type="Bot")),
                        dict(performed_via_github_app={"id": 10}),
                        dict(body=body.replace(self.head, self.head[:7])), dict(body=body.replace(self.head, "0"*40)),
                        dict(body=body.replace(str(self.report["id"]), "42")), dict(body="Owner: baseline approved"), dict(body=review.owner_payload()),
                        dict(body=body[:-5] + "AAAA"),
                        dict(body=body + "\nPosted by an agent at the owner's request."),
                        dict(updated_at="2026-12-02T01:00:00Z"),
                        dict.fromkeys(("created_at", "updated_at"), "2026-11-30T00:00:00Z"),
                        dict.fromkeys(("created_at", "updated_at"), "2026-12-04T00:00:00Z")):
            with self.subTest(changes=changes), patch.dict(self.approval, changes):
                self.denied()

    def test_report_identity_bytes_and_scope(self):
        for changes in (dict(body=self.report["body"] + "edited"), dict(user=dict(self.owner, id=42)),
                        dict(html_url=self.url + "#issuecomment-42")):
            with self.subTest(changes=changes), patch.dict(self.report, changes):
                self.denied()
        for changes in (dict(html_url=self.url + "0"), dict(head={"sha": self.rev}), dict(base={"ref": "other"})):
            with self.subTest(changes=changes), patch.dict(self.pr, changes):
                self.denied()

    def test_ancestry_and_both_source_trees(self):
        with patch.dict(self.relation, behind_by=1):
            self.denied()
        for changed in (("other library", "bundle"), ("src", "other patches")):
            with self.subTest(changed=changed), patch.dict(self.trees, {self.rev: changed}):
                self.denied()

    def test_premerge_status_cannot_seal_a_release(self):
        self.pr["merged_at"] = None
        for comments, expected in (([self.report], "awaiting"), ([self.report, self.approval], "Verified hardware signature")):
            with self.subTest(expected=expected), contextlib.redirect_stdout(io.StringIO()) as out:
                self.comments[:] = comments
                review.show_owner_status()
                self.assertIn(expected, out.getvalue())
                self.denied()

    def test_formal_review_path_and_unresolved_changes(self):
        other = dict(user={"login": "another"}, state="CHANGES_REQUESTED", commit_id=self.head,
                     author_association="COLLABORATOR")
        self.reviews.append(other)
        self.denied()
        self.comments.clear()
        self.reviews.append(dict(other, state="APPROVED"))
        self.denied()
        for changes in (dict(commit_id=self.rev), dict(state="DISMISSED"),
                        dict(author_association="NONE"), dict(user=self.owner)):
            with self.subTest(changes=changes):
                self.reviews[:] = [dict(other, state="APPROVED") | changes]
                self.denied()

    def test_cross_repository_view_requires_the_same_owner_and_signature(self):
        self.approval["author_association"] = "NONE"
        self.assertEqual(review.release_receipt()["owner_attestation"]["html_url"], self.approval["html_url"])
        with contextlib.redirect_stdout(io.StringIO()) as out:
            review.show_owner_status(require_signature=True)
        self.assertIn("Verified hardware signature: " + self.approval["html_url"], out.getvalue())
        for change in (dict(user=dict(self.owner, id=42)), dict(body=review.owner_payload())):
            with self.subTest(change=change), patch.dict(self.approval, change), contextlib.redirect_stdout(io.StringIO()):
                with self.assertRaisesRegex(SystemExit, "hardware signature missing or invalid"):
                    review.show_owner_status(require_signature=True)
                self.denied()
        self.reviews.append(dict(user=self.owner, state="CHANGES_REQUESTED", commit_id=self.head, author_association="NONE"))
        self.denied()

    def test_required_premerge_check_fails_without_an_attestation(self):
        self.pr["merged_at"] = None
        self.comments[:] = [self.report]
        with contextlib.redirect_stdout(io.StringIO()), self.assertRaisesRegex(SystemExit, "hardware signature missing"):
            review.show_owner_status(require_signature=True)

    def test_signature_on_another_review_or_pin_is_refused(self):
        for field in ("vendored_archive_sha256", "vendored_lock_sha256"):
            with self.subTest(field=field), patch.dict(review.PIN, {field: "0" * 64}):
                self.denied()
