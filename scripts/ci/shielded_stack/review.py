"""Verify approval of the pinned Orchard and Halo 2 patches before sealing a release."""
import argparse
import base64
import binascii
import hashlib
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path
from stack import PIN

OWNER_KEY = Path(__file__).with_name("orchard-owner.spki")
SIGNATURE_PREFIX = "PIV-P256-SHA256 "
TRUSTED = ("OWNER", "MEMBER", "COLLABORATOR")

def pages(path):
    return [r for page in json.loads(subprocess.check_output(
        ["gh", "api", "--paginate", "--slurp", "repos/" + PIN["repository"] + "/" + path])) for r in page]

def get(path):
    return json.loads(subprocess.check_output(["gh", "api", "repos/" + PIN["repository"] + "/" + path]))

def patch_trees(revision):
    tree = get("git/commits/" + revision)["tree"]["sha"]
    entries = {e["path"]: e["sha"] for e in get("git/trees/" + tree)["tree"]}
    return entries["src"], entries["dinero-qualification"]

def matches_source(revision, head):
    if head == revision:
        return True
    # The reviewed PR can add its workflow above the pinned source commit.
    relation = get(f"compare/{revision}...{head}")
    return relation["behind_by"] == 0 and patch_trees(head) == patch_trees(revision)

def owner_payload():
    rule = PIN["owner_review"]
    fields = {"action": "approve-orchard-and-halo2", "schema": "org.dinerolabs.orchard-approval.v1",
              "repository": PIN["repository"], "pull_request": rule["pull_request"], "base": rule["base"],
              "owner_id": rule["owner_user_id"], "head": rule["head"], "source": PIN["revision"],
              "review_id": rule["comment_id"], "review_sha256": rule["body_sha256"],
              "vendored_archive_sha256": PIN["vendored_archive_sha256"],
              "vendored_lock_sha256": PIN["vendored_lock_sha256"]}
    return json.dumps(fields, sort_keys=True, separators=(",", ":")) + "\n"

def signed_comment(body):
    statement = owner_payload()
    prefix = statement + SIGNATURE_PREFIX
    if not body.startswith(prefix):
        return False
    encoded = body[len(prefix):].removesuffix("\n")
    if not re.fullmatch(r"[A-Za-z0-9+/=]{12,100}", encoded):
        return False
    try:
        signature = base64.b64decode(encoded, validate=True)
    except binascii.Error:
        return False
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "signature.der"
        path.write_bytes(signature)
        result = subprocess.run(["openssl", "dgst", "-sha256", "-verify", OWNER_KEY, "-signature", path],
                                input=statement.encode(), capture_output=True, check=False)
    return result.returncode == 0

def comment_evidence(comment):
    fields = {key: comment[key] for key in ("html_url", "created_at", "updated_at", "body")}
    fields["user"] = {key: comment["user"][key] for key in ("id", "login")}
    return fields

def owner_review(pr):
    """Recognize only the specific independent report recorded for this fork PR and head."""
    rule = PIN["owner_review"]
    url = f"https://github.com/{PIN['repository']}/pull/{rule['pull_request']}"
    head = pr["head"]["sha"]
    if pr["html_url"] != url or head != rule["head"] or pr["base"]["ref"] != rule["base"]:
        return None

    comments = pages(f"issues/{pr['number']}/comments")
    review_id = rule["comment_id"]
    report = next((c for c in comments if c["html_url"] == f"{url}#issuecomment-{review_id}"), None)
    # Claude's report was posted through the owner's GitHub account. Bind its exact text
    # to the full reviewed SHA, even though the report's heading abbreviates that SHA.
    if (report is None or report["user"]["id"] != rule["owner_user_id"]
            or hashlib.sha256(report["body"].encode()).hexdigest() != rule["body_sha256"]):
        return None

    # A cross-repository Actions token can see NONE for a private org member.
    # The pinned user ID and hardware signature bind the owner in either API view.
    attestation = next((c for c in comments
                        if c["user"]["id"] == rule["owner_user_id"] and c["user"]["type"] == "User"
                        and c.get("performed_via_github_app") is None
                        and c["created_at"] == c["updated_at"]
                        and report["updated_at"] <= c["created_at"]
                        and (not pr["merged_at"] or c["created_at"] <= pr["merged_at"])
                        and signed_comment(c["body"])), None)
    return dict(method="hardware_owner_signature_and_recorded_ai_review",
                recorded_review=dict(comment_evidence(report), reviewer=rule["reviewer"],
                                        body_sha256=rule["body_sha256"]),
                owner_attestation=comment_evidence(attestation) if attestation else None)

def show_owner_status(*, require_signature=False):
    rule = PIN["owner_review"]
    pr = get(f"pulls/{rule['pull_request']}")
    evidence = owner_review(pr)
    if not evidence or not matches_source(PIN["revision"], pr["head"]["sha"]):
        raise SystemExit("recorded review does not match the pinned source and current Orchard PR head")
    print("Verified recorded AI review:", evidence["recorded_review"]["html_url"])
    if evidence["owner_attestation"]:
        print("Verified hardware signature:", evidence["owner_attestation"]["html_url"])
    elif require_signature:
        raise SystemExit("owner hardware signature missing or invalid for the pinned Orchard review")
    else:
        print("Informational: awaiting the owner’s hardware signature on the recorded review.")

def sign_with_yubikey():
    """Interactive owner action. Print a comment for the owner to inspect and post."""
    from getpass import getpass
    from cryptography.hazmat.primitives import hashes, serialization
    from ykman.device import list_all_devices
    from yubikit.core.smartcard import SmartCardConnection
    from yubikit.piv import KEY_TYPE, PIN_POLICY, PivSession, SLOT, TOUCH_POLICY

    if not sys.stdin.isatty():
        raise SystemExit("Run in your own terminal with your YubiKey present.")
    rule = PIN["owner_review"]
    pr = get(f"pulls/{rule['pull_request']}")
    if pr["merged_at"] or not owner_review(pr) or not matches_source(PIN["revision"], pr["head"]["sha"]):
        raise SystemExit("The open PR and recorded review must match the pinned source.")
    payload = owner_payload()
    print("Review the approval payload and recorded report before using your key.", file=sys.stderr)
    print(payload, pr["html_url"] + "#issuecomment-" + str(rule["comment_id"]), file=sys.stderr)
    (device, _), = list_all_devices([SmartCardConnection])
    with device.open_connection(SmartCardConnection) as connection:
        piv = PivSession(connection)
        slot = piv.get_slot_metadata(SLOT.SIGNATURE)
        public = slot.public_key.public_bytes(serialization.Encoding.PEM,
                                              serialization.PublicFormat.SubjectPublicKeyInfo)
        if (public != OWNER_KEY.read_bytes() or not slot.generated or slot.pin_policy != PIN_POLICY.ALWAYS
                or slot.touch_policy != TOUCH_POLICY.ALWAYS):
            raise SystemExit("The inserted key or its per-signature PIN/touch policy differs from enrollment.")
        piv.verify_pin(getpass("PIV PIN for approving the displayed revision: "))
        print("Touch your YubiKey to sign.", file=sys.stderr)
        signature = piv.sign(SLOT.SIGNATURE, KEY_TYPE.ECCP256, payload.encode(), hashes.SHA256())
    body = payload + SIGNATURE_PREFIX + base64.b64encode(signature).decode()
    if not signed_comment(body):
        raise SystemExit("Signature verification failed.")
    print(body)

def release_receipt():
    rev = PIN["revision"]
    rule = PIN["owner_review"]
    pr = get(f"pulls/{rule['pull_request']}")
    head = pr["head"]["sha"]
    if pr["merged_at"] and head == rule["head"] and matches_source(rev, head):
        states = {}
        for item in pages(f"pulls/{pr['number']}/reviews"):
            if item["state"] != "COMMENTED":
                states[item["user"]["login"]] = item
        blocked = any(r["state"] == "CHANGES_REQUESTED" and r["commit_id"] == head
                      and (r["user"].get("id") == rule["owner_user_id"] or r["author_association"] in TRUSTED)
                      for r in states.values())
        evidence = owner_review(pr)
        if not blocked and evidence and evidence["owner_attestation"]:
            return dict(revision=rev, reviewed_commit=head, pull_request=pr["html_url"], **evidence)
    raise SystemExit("pinned patches require a merged PR with exact-revision approval signed by the owner's hardware key")

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--sign-with-yubikey", action="store_true", help="interactively sign the displayed approval using PIV slot 9c")
    modes.add_argument("--owner-payload", action="store_true", help="print the exact approval bytes for owner signing")
    modes.add_argument("--owner-status", action="store_true",
                        help="show the recorded review and pending or posted owner comment before merge")
    modes.add_argument("--require-owner-approval", action="store_true",
                       help="require the hardware-signed owner approval for the reviewed revision before merge")
    args = parser.parse_args()
    if args.sign_with_yubikey:
        sign_with_yubikey()
    elif args.owner_payload:
        print(owner_payload(), end="")
    elif args.owner_status or args.require_owner_approval:
        show_owner_status(require_signature=args.require_owner_approval)
    else:
        print(json.dumps(release_receipt(), indent=2))
