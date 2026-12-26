#!/usr/bin/env python3
"""Fetch every pinned desktop snapshot input from the snapshot store.

The catalog names the store once and pins each payload. Full-v6 inputs go
through fetch_desktop_primary.fetch(), which requires the publisher
signature. The v4 and v5 bases have no publisher signature: their payload
and manifest must match the catalog pin exactly. Native import/restart
qualification is separate.
"""

import argparse
import hashlib
from http.client import HTTPException
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
from urllib.error import HTTPError, URLError
from urllib.parse import urlsplit

sys.path.insert(0, str(Path(__file__).resolve().parent))
from fetch_desktop_primary import _download, fetch, store_url
from snapshot_transport import inspect


def fetch_base(catalog_path: Path, pin: dict, destination: Path, *,
               allow_file: bool = False) -> tuple[Path, Path]:
    """Stage one v4 or v5 base and its manifest from the store."""
    name = pin["filename"]
    manifest_name = pin.get("manifest_filename", name + ".manifest.json")
    if any(not isinstance(item, str) or Path(item).name != item or item.startswith(".")
           for item in (name, manifest_name)) or not name.endswith(".dat"):
        raise ValueError("unsafe snapshot filename")
    if type(pin.get("bytes")) is not int or pin["bytes"] < 68 or pin["bytes"] > 536870912:
        raise ValueError(f"{name}: invalid pinned payload length")
    urls = [store_url(catalog_path, name), store_url(catalog_path, manifest_name)]
    for url in urls:
        scheme = urlsplit(url).scheme
        if scheme != "https" and not (allow_file and scheme == "file"):
            raise ValueError("snapshot store URL must use HTTPS")
    destination.mkdir(parents=True, exist_ok=True)
    payload_out = destination / name
    manifest_out = destination / manifest_name
    if payload_out.exists() or manifest_out.exists():
        raise ValueError("desktop snapshot destination already contains pinned files")
    with tempfile.TemporaryDirectory(prefix=".desktop-base-", dir=destination) as work:
        manifest = Path(work) / manifest_name
        _download(urls[1], manifest, 1024 * 1024)
        data = json.loads(manifest.read_text(encoding="utf-8"))
        identity = data.get("snapshot")
        if (data.get("network") != "mainnet" or not isinstance(identity, dict) or
                identity.get("snapshot_file") != name):
            raise ValueError(f"{name}: manifest network or filename differs")
        for field in ("height", "block_hash", "bytes", "sha256"):
            if identity.get(field) != pin[field]:
                raise ValueError(f"{name}: manifest differs from pinned {field}")
        payload = Path(work) / name
        _download(urls[0], payload, pin["bytes"])
        if payload.stat().st_size != pin["bytes"]:
            raise ValueError(f"{name}: payload length differs from pin")
        digest = hashlib.sha256()
        with payload.open("rb") as stream:
            for chunk in iter(lambda: stream.read(1024 * 1024), b""):
                digest.update(chunk)
        if digest.hexdigest() != pin["sha256"]:
            raise ValueError(f"{name}: payload checksum differs from pin")
        if inspect(payload)[:3] != (pin["format_version"], pin["height"], pin["block_hash"]):
            raise ValueError(f"{name}: payload version, height or base hash differs from pin")
        os.replace(payload, payload_out)
        os.replace(manifest, manifest_out)
    return payload_out, manifest_out


def _interrupted(exc: BaseException) -> bool:
    """True for a dropped or unavailable connection; false for a missing or refused input."""
    if isinstance(exc, ValueError) and exc.__cause__ is not None:
        exc = exc.__cause__  # fetch() reports a failed signature download this way
    if isinstance(exc, HTTPError):
        return exc.code >= 500
    if isinstance(exc, URLError):
        return not isinstance(exc.reason, FileNotFoundError)
    return isinstance(exc, (TimeoutError, ConnectionError, HTTPException))


def _repeat(action, pause):
    # A failed attempt leaves nothing in the destination, so it can be repeated.
    for wait in (1, 2, 4, None):
        try:
            return action()
        except Exception as exc:
            if wait is None or not _interrupted(exc):
                raise
            print(f"snapshot download interrupted ({exc}); trying again", file=sys.stderr)
            pause(wait)


def fetch_inputs(catalog_path: Path, destination: Path, *,
                 primary_payload_url: str | None = None,
                 primary_manifest_url: str | None = None,
                 primary_signature_url: str | None = None,
                 publisher_key: Path | None = None, allow_file: bool = False,
                 pause=time.sleep) -> list[Path]:
    """Stage the primary and every fallback of the catalog, in catalog order."""
    catalog = json.loads(catalog_path.read_text(encoding="utf-8"))
    staged = [_repeat(lambda: fetch(
        primary_payload_url, primary_manifest_url, catalog_path, destination,
        signature_url=primary_signature_url, publisher_key=publisher_key,
        allow_file=allow_file), pause)[0]]
    for pin in catalog["fallbacks"]:
        if pin.get("format_version") == 6:
            staged.append(_repeat(lambda: fetch(
                None, None, catalog_path, destination, publisher_key=publisher_key,
                allow_file=allow_file, fallback_height=pin["height"]), pause)[0])
        else:
            staged.append(_repeat(lambda: fetch_base(
                catalog_path, pin, destination, allow_file=allow_file), pause)[0])
    return staged


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--destination", type=Path, required=True)
    parser.add_argument("--catalog", type=Path, default=Path(__file__).with_name("desktop-inputs-candidate.json"))
    parser.add_argument("--primary-payload-url", help="only for a primary that is not in the store yet")
    parser.add_argument("--primary-manifest-url", help="publisher manifest of that primary")
    parser.add_argument("--primary-signature-url", help="inferred from the manifest URL if absent")
    args = parser.parse_args()
    try:
        for path in fetch_inputs(args.catalog, args.destination,
                                 primary_payload_url=args.primary_payload_url or None,
                                 primary_manifest_url=args.primary_manifest_url or None,
                                 primary_signature_url=args.primary_signature_url or None):
            print(path)
    except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError, HTTPException) as exc:
        parser.exit(1, f"desktop snapshot inputs refused: {exc}\n")
