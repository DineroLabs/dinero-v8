"""Every desktop snapshot input comes from the one store the catalog names."""

import hashlib
import json
import datetime as dt
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest
from unittest import mock
from urllib.error import HTTPError

import fetch_desktop_inputs
import fetch_desktop_primary
from fetch_desktop_inputs import fetch_base, fetch_inputs
from fetch_desktop_primary import fetch

PRIMARY = "dinero-assumeutxo-210111-v6-full.dat"
FALLBACK = "dinero-assumeutxo-206275-v6-full.dat"
V5_BASE = "dinero-assumeutxo-148375-v5.dat"
V4_BASE = "dinero-assumeutxo-99677-v4.dat"
V4_MANIFEST = "dinero-assumeutxo-99677-v4.manifest.json"


def payload(version, height):
    header = bytearray(68)
    header[:4] = b"UXTO"
    struct.pack_into("<I", header, 4, version)
    header[8:40] = bytes([height % 251]) * 32
    struct.pack_into("<I", header, 40, height)
    body = bytes(header)
    if version == 6:
        section = b"ORCH" + struct.pack("<I", 1) + b"\x01"
        body += struct.pack("<Q", len(section)) + section
    return body + hashlib.sha256(body).digest()


@unittest.skipUnless(shutil.which("openssl"), "OpenSSL CLI unavailable")
class FetchDesktopInputsTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.store = self.root / "store"
        self.store.mkdir()
        self.catalog = self.root / "catalog.json"
        self.private = self.root / "publisher.key"
        self.public = self.root / "publisher.pub"
        subprocess.run(["openssl", "genpkey", "-algorithm", "Ed25519", "-out", str(self.private)],
                       check=True, capture_output=True)
        subprocess.run(["openssl", "pkey", "-in", str(self.private), "-pubout", "-out", str(self.public)],
                       check=True, capture_output=True)
        pins = [self.publish(PRIMARY, 6, 210111), self.publish(FALLBACK, 6, 206275),
                self.publish(V5_BASE, 5, 148375), self.publish(V4_BASE, 4, 99677, V4_MANIFEST)]
        self.write_catalog({"schema": "dinero.desktop-snapshot-inputs.v1",
                            "store": self.store.as_uri(),
                            "primary": pins[0], "fallbacks": pins[1:]})

    def write_catalog(self, catalog):
        self.catalog.write_text(json.dumps(catalog))

    def publish(self, name, version, height, manifest_name=None):
        """Put one snapshot in the store the way a release holds it."""
        data = payload(version, height)
        (self.store / name).write_bytes(data)
        pin = {"filename": name, "height": height, "format_version": version,
               "block_hash": data[8:40][::-1].hex(), "bytes": len(data),
               "sha256": hashlib.sha256(data).hexdigest()}
        identity = {"snapshot_file": name, **{k: pin[k] for k in ("height", "block_hash", "bytes", "sha256")}}
        manifest = {"network": "mainnet", "snapshot": identity}
        if version == 6:
            pin["snapshot_profile"] = "full"
            manifest.update(format_version=6, snapshot_profile="full",
                            generated_at=dt.datetime.now(dt.timezone.utc).strftime("%Y%m%dT%H%M%SZ"))
            signed = self.store / (name + ".publisher.manifest.json")
            signed.write_text(json.dumps(manifest))
            subprocess.run(["openssl", "pkeyutl", "-sign", "-inkey", str(self.private), "-rawin",
                            "-in", str(signed), "-out", str(self.store / (name + ".publisher.manifest.sig"))],
                           check=True, capture_output=True)
        else:
            if version == 5:
                manifest["format_version"] = 5
            if manifest_name:
                pin["manifest_filename"] = manifest_name
            (self.store / (manifest_name or name + ".manifest.json")).write_text(json.dumps(manifest))
        return pin

    def fetch_all(self, destination, **options):
        return fetch_inputs(self.catalog, destination, publisher_key=self.public,
                            allow_file=True, **options)

    def test_every_catalog_entry_is_fetched_from_the_store(self):
        destination = self.root / "inputs"
        staged = self.fetch_all(destination)
        self.assertEqual([path.name for path in staged], [PRIMARY, FALLBACK, V5_BASE, V4_BASE])
        expected = {V5_BASE, V5_BASE + ".manifest.json", V4_BASE, V4_MANIFEST}
        for name in (PRIMARY, FALLBACK):
            expected |= {name, name + ".manifest.json", name + ".publisher.manifest.json",
                         name + ".publisher.manifest.sig", name + ".publisher.receipt.json"}
        self.assertEqual({path.name for path in destination.iterdir()}, expected)
        for name in (PRIMARY, FALLBACK, V5_BASE, V4_BASE):
            self.assertEqual((destination / name).read_bytes(), (self.store / name).read_bytes())
        self.assertEqual((destination / V4_MANIFEST).read_bytes(), (self.store / V4_MANIFEST).read_bytes())

    def test_one_full_v6_input_defaults_to_the_store(self):
        destination = self.root / "one"
        fetch(None, None, self.catalog, destination, publisher_key=self.public,
              allow_file=True, fallback_height=206275)
        self.assertEqual((destination / FALLBACK).read_bytes(), (self.store / FALLBACK).read_bytes())
        with self.assertRaisesRegex(ValueError, "given together"):
            fetch((self.store / PRIMARY).as_uri(), None, self.catalog, self.root / "half",
                  publisher_key=self.public, allow_file=True)

    def test_primary_not_yet_in_the_store_comes_from_the_given_urls(self):
        staging = self.root / "staging"
        staging.mkdir()
        for suffix, staged in (("", "snapshot.dat"), (".publisher.manifest.json", "manifest.json"),
                               (".publisher.manifest.sig", "manifest.sig")):
            (self.store / (PRIMARY + suffix)).rename(staging / staged)
        with self.assertRaises(OSError):
            self.fetch_all(self.root / "absent")
        staged = self.fetch_all(self.root / "candidate",
                                primary_payload_url=(staging / "snapshot.dat").as_uri(),
                                primary_manifest_url=(staging / "manifest.json").as_uri())
        self.assertEqual(len(staged), 4)

    def test_catalog_without_a_store_is_refused(self):
        catalog = json.loads(self.catalog.read_text())
        del catalog["store"]
        self.write_catalog(catalog)
        with self.assertRaisesRegex(ValueError, "names no snapshot store"):
            self.fetch_all(self.root / "nowhere")

    def test_store_must_use_https(self):
        with self.assertRaisesRegex(ValueError, "must use HTTPS"):
            fetch_inputs(self.catalog, self.root / "plain", publisher_key=self.public)
        pin = json.loads(self.catalog.read_text())["fallbacks"][1]
        with self.assertRaisesRegex(ValueError, "must use HTTPS"):
            fetch_base(self.catalog, pin, self.root / "plain-base")

    def test_unsigned_base_must_match_its_pin_exactly(self):
        catalog = json.loads(self.catalog.read_text())
        pin = catalog["fallbacks"][1]
        original = (self.store / V5_BASE).read_bytes()

        def refused(message, folder):
            destination = self.root / folder
            with self.assertRaisesRegex(ValueError, message):
                fetch_base(self.catalog, pin, destination, allow_file=True)
            self.assertEqual(list(destination.iterdir()), [])

        changed = bytearray(original)
        changed[-1] ^= 1
        (self.store / V5_BASE).write_bytes(changed)
        refused("payload checksum differs from pin", "changed")
        (self.store / V5_BASE).write_bytes(original + b"\0")
        refused("exceeds pinned length", "long")
        (self.store / V5_BASE).write_bytes(original[:-1])
        refused("payload length differs from pin", "short")
        (self.store / V5_BASE).write_bytes(original)

        manifest_path = self.store / (V5_BASE + ".manifest.json")
        manifest = json.loads(manifest_path.read_text())
        for field, value in (("height", 148376), ("sha256", "00" * 32), ("snapshot_file", "other.dat")):
            edited = json.loads(json.dumps(manifest))
            edited["snapshot"][field] = value
            manifest_path.write_text(json.dumps(edited))
            refused("manifest", "manifest-" + field)
        manifest_path.write_text(json.dumps(manifest))

        # A pin for another base cannot admit these bytes.
        pin["height"] = 148376
        manifest["snapshot"]["height"] = 148376
        manifest_path.write_text(json.dumps(manifest))
        refused("payload version, height or base hash differs from pin", "header")

    def http_error(self, code):
        error = HTTPError("https://store/file", code, "status", None, None)
        self.addCleanup(error.close)
        return error

    def interrupted(self, failures_per_url, error=TimeoutError("timed out")):
        """Fail the first downloads of each URL the way a dropped connection does."""
        real = fetch_desktop_primary._download
        seen = {}

        def download(url, destination, limit):
            seen[url] = seen.get(url, 0) + 1
            if seen[url] <= failures_per_url:
                raise error
            real(url, destination, limit)

        return (mock.patch.object(fetch_desktop_primary, "_download", download),
                mock.patch.object(fetch_desktop_inputs, "_download", download))

    def test_interrupted_downloads_are_repeated(self):
        pauses = []
        first, second = self.interrupted(1)
        with first, second:
            staged = self.fetch_all(self.root / "interrupted", pause=pauses.append)
        self.assertEqual(len(staged), 4)
        # Three files for each full-v6 input, two for each older base.
        self.assertEqual(pauses, [1, 2, 4, 1, 2, 4, 1, 2, 1, 2])
        for name in (PRIMARY, FALLBACK, V5_BASE, V4_BASE):
            self.assertEqual((self.root / "interrupted" / name).read_bytes(), (self.store / name).read_bytes())

        pauses.clear()
        first, second = self.interrupted(1, self.http_error(503))
        with first, second:
            self.fetch_all(self.root / "unavailable", pause=pauses.append)
        self.assertEqual(len(pauses), 10)

    def test_a_download_that_keeps_failing_stops_the_fetch(self):
        pauses = []
        first, second = self.interrupted(99)
        with first, second, self.assertRaises(TimeoutError):
            self.fetch_all(self.root / "down", pause=pauses.append)
        self.assertEqual(pauses, [1, 2, 4])

    def test_a_refused_or_missing_input_is_not_asked_for_again(self):
        pauses = []
        (self.store / (V5_BASE + ".manifest.json")).unlink()
        with self.assertRaises(OSError):
            self.fetch_all(self.root / "missing", pause=pauses.append)
        first, second = self.interrupted(99, self.http_error(404))
        with first, second, self.assertRaises(HTTPError):
            self.fetch_all(self.root / "not-found", pause=pauses.append)
        changed = bytearray((self.store / FALLBACK).read_bytes())
        changed[-1] ^= 1
        (self.store / FALLBACK).write_bytes(changed)
        with self.assertRaises(ValueError):
            self.fetch_all(self.root / "refused", pause=pauses.append)
        self.assertEqual(pauses, [])

    def test_fetched_files_are_never_overwritten(self):
        destination = self.root / "twice"
        pin = json.loads(self.catalog.read_text())["fallbacks"][2]
        fetch_base(self.catalog, pin, destination, allow_file=True)
        with self.assertRaisesRegex(ValueError, "already contains pinned files"):
            fetch_base(self.catalog, pin, destination, allow_file=True)

    def test_unsafe_names_are_refused(self):
        pin = json.loads(self.catalog.read_text())["fallbacks"][2]
        for name in ("../" + V4_MANIFEST, "nested/" + V4_MANIFEST, ".."):
            pin["manifest_filename"] = name
            with self.assertRaisesRegex(ValueError, "unsafe snapshot filename"):
                fetch_base(self.catalog, pin, self.root / "unsafe", allow_file=True)


if __name__ == "__main__":
    unittest.main()
