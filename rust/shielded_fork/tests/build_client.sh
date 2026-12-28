#!/usr/bin/env bash
# Build a standalone wallet ABI test against the prepared, offline source tree.
set -euo pipefail
cd "$(dirname "$0")/.."
export CARGO_HOME="$PWD/build/cargo-home"
export CARGO_BUILD_JOBS="${CARGO_BUILD_JOBS:-2}"
case "${1:-}" in
    macos)
        export CARGO_TARGET_DIR="$PWD/build/desktop-ffi"
        cargo build --release --frozen
        cc -std=c11 -Wall -Wextra -Werror -Iinclude tests/client.c \
            "$CARGO_TARGET_DIR/release/libdinero_shielded_fork.a" -framework Security -framework CoreFoundation -o build/client-macos
        ;;
    ios-sim)
        export CARGO_TARGET_DIR="$PWD/build/apple"
        target=aarch64-apple-ios-sim
        cargo build --release --frozen --target "$target"
        xcrun --sdk iphonesimulator clang -target arm64-apple-ios18.0-simulator \
            -isysroot "$(xcrun --sdk iphonesimulator --show-sdk-path)" -std=c11 -Wall -Wextra -Werror -Iinclude tests/client.c \
            "$CARGO_TARGET_DIR/$target/release/libdinero_shielded_fork.a" -framework Security -framework CoreFoundation -o build/client-ios
        ;;
    android)
        export CARGO_TARGET_DIR="$PWD/build/android"
        target=aarch64-linux-android
        case "$(uname -s)" in Darwin) host=darwin-x86_64 ;; Linux) host=linux-x86_64 ;; *) exit 2 ;; esac
        compiler="${ANDROID_NDK_HOME:?Set ANDROID_NDK_HOME to the installed NDK}/toolchains/llvm/prebuilt/$host/bin/aarch64-linux-android28-clang"
        export CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER="$compiler" CC_aarch64_linux_android="$compiler"
        cargo build --release --frozen --target "$target"
        "$compiler" -std=c11 -Wall -Wextra -Werror -Iinclude tests/client.c \
            "$CARGO_TARGET_DIR/$target/release/libdinero_shielded_fork.a" -ldl -lm -llog -o build/client-android
        ;;
    *) echo "Usage: $0 macos|ios-sim|android" >&2; exit 2 ;;
esac
