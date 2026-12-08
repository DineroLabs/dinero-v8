#!/usr/bin/env bash
set -euo pipefail
platform="$1"
tools_dir="$(cd "$(dirname "$0")" && pwd)"
mkdir -p wallet-evidence
status=0
case "$platform" in
  core)
    for stack in upstream vendored; do
      python3 "$tools_dir/wallet_cycle.py" bins/linux-prior/test_orchard_wallet_cycle_daemon \
          "bins/linux-$stack/test_orchard_wallet_cycle_daemon" bins/linux-upstream/test_orchard_wallet_cycle_daemon \
          "wallet-evidence/$stack" || status=1
    done
    exit "$status" ;;
  ios)
    host=macos
    runtime=$(xcrun simctl list runtimes -j | python3 -c 'import json,sys; print(next(r["identifier"] for r in reversed(json.load(sys.stdin)["runtimes"]) if r["isAvailable"] and ".iOS-" in r["identifier"]))')
    serial=$(xcrun simctl create DineroQualification com.apple.CoreSimulator.SimDeviceType.iPhone-16 "$runtime")
    trap 'xcrun simctl shutdown "$serial" || true; xcrun simctl delete "$serial"' EXIT
    xcrun simctl boot "$serial"
    xcrun simctl bootstatus "$serial" -b ;;
  android)
    host=linux
    serial=$(adb get-serialno)
    [[ "$serial" == emulator-* ]] ;;
  *) exit 2 ;;
esac
for stack in upstream vendored; do
  python3 "$tools_dir/mobile_wallet.py" --platform "$platform" --serial "$serial" \
    --old-node "bins/$host-prior/test_orchard_mobile_cycle_daemon" \
    --new-node "bins/$host-$stack/test_orchard_mobile_cycle_daemon" \
    --prior "bins/$platform-prior" --candidate "bins/$platform-$stack" \
    --rollback "bins/$platform-upstream" --output "wallet-evidence/$stack" || status=1
done
exit "$status"
