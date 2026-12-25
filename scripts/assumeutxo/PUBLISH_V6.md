# Signed v6 snapshot publisher

`publish_v6_snapshot.sh` stages a format-v6 snapshot from the running archival
daemon. It retains that candidate until its base is buried by 288 blocks,
checks selected-chain ancestry, verifies the manifest signature, starts a
throwaway node to prove native import, then atomically updates `latest`.

The staging and serving paths include the profile. Compact iOS snapshots use
`/var/lib/dinero/snapshots/compact-v6` and
`/var/www/dinero-snapshots/compact-v6`; a pre-existing legacy `pending.dat`
under `/var/lib/dinero/snapshots` is never reused. The publisher rejects any
export whose format is not v6 or whose profile differs from the requested one.
The signing key remains on the server at `/etc/dinero-snapshot/ed25519.key`. It
signs `manifest.sig` for existing phone apps only. Release snapshots and
`manifest.release.sig` use a separate key that is never stored on a server; see
`docs/RELEASE_BUILDS.md`.

To install the compact publisher on a host that serves `/snapshot/compact-v6`:

1. Copy `publish_v6_snapshot.sh` to
   `/usr/local/bin/dinero-snapshot-publish-v6.sh` and `snapshot_transport.py`
   to `/usr/local/bin/snapshot_transport.py`.
2. Install the two `systemd/dinero-snapshot-compact-v6.*` units under
   `/etc/systemd/system`, then run `systemctl daemon-reload`.
3. Run `bash -n /usr/local/bin/dinero-snapshot-publish-v6.sh` and
   `systemd-analyze verify` on the service and timer. Check that the archival
   daemon is healthy and the signing key exists.
4. Start the service once to stage a candidate; it should report that the
   base is waiting for height + 288. Enable and start its timer for hourly
   maturity checks. Check `journalctl -u dinero-snapshot-compact-v6.service`
   until the native gate passes and the `latest` symlink advances.
5. Verify the served manifest signature and payload hash from a separate
   machine. Confirm the iOS app accepts its profile and advances locally.

Keep the older `dinero-snapshot.timer` disabled. It targets the legacy root
feed and can reuse the old v5 pending candidate.
