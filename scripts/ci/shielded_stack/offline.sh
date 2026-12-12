#!/usr/bin/env bash
set -euo pipefail
# Toolchain, SDK, submodule and OpenSSL acquisition happens before this step.
export CARGO_NET_OFFLINE=true
case "$(uname -s)" in
  Linux)
    exec sudo unshare --net -- sudo -u "$(id -un)" env PATH="$PATH" HOME="$HOME" \
      RUSTUP_HOME="${RUSTUP_HOME:-$HOME/.rustup}" CARGO_NET_OFFLINE=true \
      ANDROID_HOME="${ANDROID_HOME:-}" BUILD_JOBS="${BUILD_JOBS:-4}" "$@"
    ;;
  Darwin)
    exec sandbox-exec -p '(version 1)(allow default)(deny network-outbound (remote ip "*:*"))(deny network-inbound (local ip "*:*"))' "$@"
    ;;
  *) exit 2 ;;
esac
