# Full-v6 server image

The root `Dockerfile`, `docker-entrypoint.sh`, and `docker-publish.yml` now
prepare the next server image. The copies in this directory are review fixtures.
Before release, check that H222237 has 288 to 1,000 descendants and the
manifest is at most seven days old. Verify native import and cold restart.

The new image takes the exact H222237 full-v6 payload and original publisher
manifest from the release, plus its detached signature. The fetch
helper requires and verifies that signature and creates the normalized runtime
manifest. It independently checks the payload profile, internal checksum,
catalog SHA-256 and byte count, and manifest age. The normalized manifest is
**unsigned** because its `snapshot_file` field changes to the installed
filename. Its catalog pin and the daemon's native
selected-chain check remain mandatory. The image retains H216548, H210111, H206275, H198077, H169068, H167856, H163965, H155650, H153578,
H153051, H148375, H99677, H73035, and H65300 for exact-base restart recovery.
H73035 is extra image lineage beyond the thirteen desktop fallbacks.

Before a release tag exists, the desktop candidate workflows and Docker manual
dry-run can take the exact snapshot, publisher manifest, and signature HTTPS
URLs as inputs. The Docker dry-run also needs the exact Linux 8.3.1 archive
and SHA256SUMS from the qualified `linux-release.yml` candidate run, staged at
HTTPS URLs with reviewed SHA-256 hashes for both files. Supply the full
`candidate_source` SHA matching this workflow's checkout. The archive includes
`SOURCE_SHA`. Docker checks it and the compiled daemon's `--version` commit
against that same SHA. Signature verification and the snapshot catalog pin
remain mandatory. Manual runs with URL overrides cannot publish an image.
The final release must carry
the `.dat`, normalized `.dat.manifest.json`, original
`.dat.publisher.manifest.json`, `.dat.publisher.manifest.sig`, and
qualification receipt. Its exact H222237 payload SHA-256 and length must come
from a successful native export, import, and restart at the frozen source SHA.
Pull-request CI checks the source and packaging rules. To qualify the image,
run the manual dry run with all fourteen fallback paths. The daemon must import
into a fresh volume and restart successfully with that same volume. The
release workflow repeats both checks with the published v8.3.1 binaries and
signed snapshot assets before pushing the image to GHCR. The `v8.2.2` tag
supplies older recovery files.
