#!/usr/bin/env bash
# Stage the recent desktop primary and all exact prior-lifecycle fallbacks.
#
# Usage: stage-snapshot-pair.sh DESTINATION_DIRECTORY
# Set DINERO_SKIP_SNAPSHOTS=1 only for an explicitly snapshot-free developer
# package. Official desktop packages must carry all fourteen data/manifest pairs.

set -euo pipefail

DEST_DIR="${1:?destination directory required}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

if [[ "${DINERO_SKIP_SNAPSHOTS:-0}" == "1" ]]; then
    echo "WARNING: snapshot staging explicitly disabled (DINERO_SKIP_SNAPSHOTS=1)" >&2
    exit 0
fi

PRIMARY_NAME="dinero-assumeutxo-222237-v6-full.dat"
V830_NAME="dinero-assumeutxo-216548-v6-full.dat"
V8211_NAME="dinero-assumeutxo-210111-v6-full.dat"
V8210_NAME="dinero-assumeutxo-206275-v6-full.dat"
V829_NAME="dinero-assumeutxo-198077-v6-full.dat"
V828_NAME="dinero-assumeutxo-169068-v6-full.dat"
PREVIOUS_RELEASE_NAME="dinero-assumeutxo-167856-v6-full.dat"
IMMEDIATE_PREVIOUS_NAME="dinero-assumeutxo-163965-v6-full.dat"
PREVIOUS_PRIMARY_NAME="dinero-assumeutxo-155650-v6-full.dat"
PRIOR_FULL_V6_NAME="dinero-assumeutxo-153578-v6-full.dat"
RECENT_FALLBACK_NAME="dinero-assumeutxo-153051-v6-full.dat"
FALLBACK_NAME="dinero-assumeutxo-148375-v5.dat"
LEGACY_FALLBACK_NAME="dinero-assumeutxo-99677-v4.dat"
OLDEST_FALLBACK_NAME="utxo-snapshot-65300.dat"
PRIMARY_DATA="${DINERO_SNAPSHOT_DAT:-${PROJECT_ROOT}/packaging/linux/snapshot/${PRIMARY_NAME}}"
PRIMARY_MANIFEST="${DINERO_SNAPSHOT_MANIFEST:-${PRIMARY_DATA}.manifest.json}"
V830_DATA="$(dirname "$PRIMARY_DATA")/$V830_NAME"
V830_MANIFEST="${V830_DATA}.manifest.json"
V8211_DATA="$(dirname "$PRIMARY_DATA")/$V8211_NAME"
V8211_MANIFEST="${V8211_DATA}.manifest.json"
V8210_DATA="$(dirname "$PRIMARY_DATA")/$V8210_NAME"
V8210_MANIFEST="${V8210_DATA}.manifest.json"
V829_DATA="$(dirname "$PRIMARY_DATA")/$V829_NAME"
V829_MANIFEST="${V829_DATA}.manifest.json"
V828_DATA="$(dirname "$PRIMARY_DATA")/$V828_NAME"
V828_MANIFEST="${V828_DATA}.manifest.json"
PREVIOUS_RELEASE_DATA="$(dirname "$PRIMARY_DATA")/$PREVIOUS_RELEASE_NAME"
PREVIOUS_RELEASE_MANIFEST="${PREVIOUS_RELEASE_DATA}.manifest.json"
IMMEDIATE_PREVIOUS_DATA="$(dirname "$PRIMARY_DATA")/$IMMEDIATE_PREVIOUS_NAME"
IMMEDIATE_PREVIOUS_MANIFEST="${IMMEDIATE_PREVIOUS_DATA}.manifest.json"
PREVIOUS_PRIMARY_DATA="$(dirname "$PRIMARY_DATA")/$PREVIOUS_PRIMARY_NAME"
PREVIOUS_PRIMARY_MANIFEST="${PREVIOUS_PRIMARY_DATA}.manifest.json"
PRIOR_FULL_V6_DATA="$(dirname "$PRIMARY_DATA")/$PRIOR_FULL_V6_NAME"
PRIOR_FULL_V6_MANIFEST="${PRIOR_FULL_V6_DATA}.manifest.json"
RECENT_FALLBACK_DATA="${DINERO_SNAPSHOT_RECENT_FALLBACK_DAT:-${PROJECT_ROOT}/packaging/linux/snapshot/${RECENT_FALLBACK_NAME}}"
RECENT_FALLBACK_MANIFEST="${DINERO_SNAPSHOT_RECENT_FALLBACK_MANIFEST:-${RECENT_FALLBACK_DATA}.manifest.json}"
FALLBACK_DATA="${DINERO_SNAPSHOT_FALLBACK_DAT:-${PROJECT_ROOT}/packaging/linux/snapshot/${FALLBACK_NAME}}"
FALLBACK_MANIFEST="${DINERO_SNAPSHOT_FALLBACK_MANIFEST:-${FALLBACK_DATA}.manifest.json}"
LEGACY_FALLBACK_DATA="${DINERO_SNAPSHOT_LEGACY_FALLBACK_DAT:-${PROJECT_ROOT}/packaging/linux/snapshot/${LEGACY_FALLBACK_NAME}}"
LEGACY_FALLBACK_MANIFEST="${DINERO_SNAPSHOT_LEGACY_FALLBACK_MANIFEST:-${LEGACY_FALLBACK_DATA}.manifest.json}"
OLDEST_FALLBACK_DATA="${DINERO_SNAPSHOT_OLDEST_FALLBACK_DAT:-${PROJECT_ROOT}/packaging/linux/snapshot/${OLDEST_FALLBACK_NAME}}"
OLDEST_FALLBACK_MANIFEST="${DINERO_SNAPSHOT_OLDEST_FALLBACK_MANIFEST:-${OLDEST_FALLBACK_DATA}.manifest.json}"

verify_and_stage() {
    local data_path="$1"
    local manifest_path="$2"
    local installed_name="$3"

    [[ -f "$data_path" ]] || { echo "ERROR: required desktop snapshot missing: $data_path" >&2; exit 1; }
    [[ -f "$manifest_path" ]] || { echo "ERROR: required desktop snapshot manifest missing: $manifest_path" >&2; exit 1; }
    python3 - "$data_path" "$manifest_path" "$installed_name" <<'PY'
import hashlib
import json
import pathlib
import sys

data_path = pathlib.Path(sys.argv[1])
manifest_path = pathlib.Path(sys.argv[2])
installed_name = sys.argv[3]
manifest = json.loads(manifest_path.read_text(encoding="utf-8"))["snapshot"]
payload = data_path.read_bytes()
actual_hash = hashlib.sha256(payload).hexdigest()
if manifest.get("snapshot_file") != installed_name:
    raise SystemExit(
        f"manifest snapshot_file={manifest.get('snapshot_file')!r}, expected {installed_name!r}"
    )
if manifest.get("sha256", "").lower() != actual_hash:
    raise SystemExit(
        f"snapshot sha256={actual_hash}, manifest={manifest.get('sha256')!r}"
    )
if int(manifest.get("bytes", -1)) != len(payload):
    raise SystemExit(
        f"snapshot bytes={len(payload)}, manifest={manifest.get('bytes')!r}"
    )
print(f"Verified {installed_name}: {len(payload)} bytes, sha256 {actual_hash}")
PY

    mkdir -p "$DEST_DIR"
    cp "$data_path" "$DEST_DIR/$installed_name"
    cp "$manifest_path" "$DEST_DIR/$installed_name.manifest.json"
}

FRESHNESS_ARGS=(--age-only)
if [[ -n "${DINERO_SNAPSHOT_TIP_HEIGHT:-}" ]]; then
    FRESHNESS_ARGS=(--tip-height "$DINERO_SNAPSHOT_TIP_HEIGHT")
fi
python3 "$PROJECT_ROOT/scripts/ci/check_snapshot_freshness.py" \
    --manifest "$PRIMARY_MANIFEST" "${FRESHNESS_ARGS[@]}"
python3 "$PROJECT_ROOT/packaging/snapshot/check_desktop_primary.py" \
    --payload "$PRIMARY_DATA" --manifest "$PRIMARY_MANIFEST" --expected-name "$PRIMARY_NAME" \
    --publisher-manifest "${PRIMARY_DATA}.publisher.manifest.json" \
    --publisher-signature "${PRIMARY_DATA}.publisher.manifest.sig"
verify_and_stage "$PRIMARY_DATA" "$PRIMARY_MANIFEST" "$PRIMARY_NAME"
python3 "$PROJECT_ROOT/packaging/snapshot/check_desktop_primary.py" \
    --recent-fallback --payload "$V830_DATA" \
    --manifest "$V830_MANIFEST" --expected-name "$V830_NAME" \
    --publisher-manifest "${V830_DATA}.publisher.manifest.json" \
    --publisher-signature "${V830_DATA}.publisher.manifest.sig"
verify_and_stage "$V830_DATA" "$V830_MANIFEST" "$V830_NAME"
python3 "$PROJECT_ROOT/packaging/snapshot/check_desktop_primary.py" \
    --recent-fallback --payload "$V8211_DATA" \
    --manifest "$V8211_MANIFEST" --expected-name "$V8211_NAME" \
    --publisher-manifest "${V8211_DATA}.publisher.manifest.json" \
    --publisher-signature "${V8211_DATA}.publisher.manifest.sig"
verify_and_stage "$V8211_DATA" "$V8211_MANIFEST" "$V8211_NAME"
python3 "$PROJECT_ROOT/packaging/snapshot/check_desktop_primary.py" \
    --recent-fallback --payload "$V8210_DATA" \
    --manifest "$V8210_MANIFEST" --expected-name "$V8210_NAME" \
    --publisher-manifest "${V8210_DATA}.publisher.manifest.json" \
    --publisher-signature "${V8210_DATA}.publisher.manifest.sig"
verify_and_stage "$V8210_DATA" "$V8210_MANIFEST" "$V8210_NAME"
python3 "$PROJECT_ROOT/packaging/snapshot/check_desktop_primary.py" \
    --recent-fallback --payload "$V829_DATA" \
    --manifest "$V829_MANIFEST" --expected-name "$V829_NAME" \
    --publisher-manifest "${V829_DATA}.publisher.manifest.json" \
    --publisher-signature "${V829_DATA}.publisher.manifest.sig"
verify_and_stage "$V829_DATA" "$V829_MANIFEST" "$V829_NAME"
python3 "$PROJECT_ROOT/packaging/snapshot/check_desktop_primary.py" \
    --recent-fallback --payload "$V828_DATA" \
    --manifest "$V828_MANIFEST" --expected-name "$V828_NAME" \
    --publisher-manifest "${V828_DATA}.publisher.manifest.json" \
    --publisher-signature "${V828_DATA}.publisher.manifest.sig"
verify_and_stage "$V828_DATA" "$V828_MANIFEST" "$V828_NAME"
python3 "$PROJECT_ROOT/packaging/snapshot/check_desktop_primary.py" \
    --recent-fallback --payload "$PREVIOUS_RELEASE_DATA" \
    --manifest "$PREVIOUS_RELEASE_MANIFEST" --expected-name "$PREVIOUS_RELEASE_NAME" \
    --publisher-manifest "${PREVIOUS_RELEASE_DATA}.publisher.manifest.json" \
    --publisher-signature "${PREVIOUS_RELEASE_DATA}.publisher.manifest.sig"
verify_and_stage "$PREVIOUS_RELEASE_DATA" "$PREVIOUS_RELEASE_MANIFEST" "$PREVIOUS_RELEASE_NAME"
python3 "$PROJECT_ROOT/packaging/snapshot/check_desktop_primary.py" \
    --recent-fallback --payload "$IMMEDIATE_PREVIOUS_DATA" \
    --manifest "$IMMEDIATE_PREVIOUS_MANIFEST" --expected-name "$IMMEDIATE_PREVIOUS_NAME" \
    --publisher-manifest "${IMMEDIATE_PREVIOUS_DATA}.publisher.manifest.json" \
    --publisher-signature "${IMMEDIATE_PREVIOUS_DATA}.publisher.manifest.sig"
verify_and_stage "$IMMEDIATE_PREVIOUS_DATA" "$IMMEDIATE_PREVIOUS_MANIFEST" "$IMMEDIATE_PREVIOUS_NAME"
python3 "$PROJECT_ROOT/packaging/snapshot/check_desktop_primary.py" \
    --recent-fallback --payload "$PREVIOUS_PRIMARY_DATA" \
    --manifest "$PREVIOUS_PRIMARY_MANIFEST" --expected-name "$PREVIOUS_PRIMARY_NAME" \
    --publisher-manifest "${PREVIOUS_PRIMARY_DATA}.publisher.manifest.json" \
    --publisher-signature "${PREVIOUS_PRIMARY_DATA}.publisher.manifest.sig"
verify_and_stage "$PREVIOUS_PRIMARY_DATA" "$PREVIOUS_PRIMARY_MANIFEST" "$PREVIOUS_PRIMARY_NAME"
python3 "$PROJECT_ROOT/packaging/snapshot/check_desktop_primary.py" \
    --recent-fallback --payload "$PRIOR_FULL_V6_DATA" \
    --manifest "$PRIOR_FULL_V6_MANIFEST" --expected-name "$PRIOR_FULL_V6_NAME" \
    --publisher-manifest "${PRIOR_FULL_V6_DATA}.publisher.manifest.json" \
    --publisher-signature "${PRIOR_FULL_V6_DATA}.publisher.manifest.sig"
verify_and_stage "$PRIOR_FULL_V6_DATA" "$PRIOR_FULL_V6_MANIFEST" "$PRIOR_FULL_V6_NAME"
python3 "$PROJECT_ROOT/packaging/snapshot/check_desktop_primary.py" \
    --recent-fallback --payload "$RECENT_FALLBACK_DATA" \
    --manifest "$RECENT_FALLBACK_MANIFEST" --expected-name "$RECENT_FALLBACK_NAME" \
    --publisher-manifest "${RECENT_FALLBACK_DATA}.publisher.manifest.json" \
    --publisher-signature "${RECENT_FALLBACK_DATA}.publisher.manifest.sig"
verify_and_stage "$RECENT_FALLBACK_DATA" "$RECENT_FALLBACK_MANIFEST" "$RECENT_FALLBACK_NAME"
verify_and_stage "$FALLBACK_DATA" "$FALLBACK_MANIFEST" "$FALLBACK_NAME"
verify_and_stage "$LEGACY_FALLBACK_DATA" "$LEGACY_FALLBACK_MANIFEST" "$LEGACY_FALLBACK_NAME"
verify_and_stage "$OLDEST_FALLBACK_DATA" "$OLDEST_FALLBACK_MANIFEST" "$OLDEST_FALLBACK_NAME"

for name in \
    "$PRIMARY_NAME" "$PRIMARY_NAME.manifest.json" \
    "$V830_NAME" "$V830_NAME.manifest.json" \
    "$V8211_NAME" "$V8211_NAME.manifest.json" \
    "$V8210_NAME" "$V8210_NAME.manifest.json" \
    "$V829_NAME" "$V829_NAME.manifest.json" \
    "$V828_NAME" "$V828_NAME.manifest.json" \
    "$PREVIOUS_RELEASE_NAME" "$PREVIOUS_RELEASE_NAME.manifest.json" \
    "$IMMEDIATE_PREVIOUS_NAME" "$IMMEDIATE_PREVIOUS_NAME.manifest.json" \
    "$PREVIOUS_PRIMARY_NAME" "$PREVIOUS_PRIMARY_NAME.manifest.json" \
    "$PRIOR_FULL_V6_NAME" "$PRIOR_FULL_V6_NAME.manifest.json" \
    "$RECENT_FALLBACK_NAME" "$RECENT_FALLBACK_NAME.manifest.json" \
    "$FALLBACK_NAME" "$FALLBACK_NAME.manifest.json" \
    "$LEGACY_FALLBACK_NAME" "$LEGACY_FALLBACK_NAME.manifest.json" \
    "$OLDEST_FALLBACK_NAME" "$OLDEST_FALLBACK_NAME.manifest.json"; do
    [[ -f "$DEST_DIR/$name" ]] || { echo "ERROR: staged snapshot artifact missing: $name" >&2; exit 1; }
done
echo "Staged verified full-v6 AssumeUTXO primary and thirteen lifecycle fallbacks in $DEST_DIR"
