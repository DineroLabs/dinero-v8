#!/usr/bin/env bash
set -euo pipefail
source_dir="$1"
platform="$2"
case "$platform" in
  native)
    (cd "$source_dir" && OPENSSL_VERSION=3.5.7 bash scripts/build-openssl-vendored.sh)
    if [[ "$(uname -s)" == Darwin ]]; then target="macos-$(uname -m)"; else target="linux-$(uname -m)"; fi
    prefix="$source_dir/third_party/openssl-3.5.7/prebuilt/$target"
    ;;
  ios|ios-device)
    (cd "$source_dir" && bash scripts/build_openssl_ios.sh)
    prefix="$source_dir/third_party/openssl-3.5.7/prebuilt/ios-simulator-arm64"
    if [[ "$platform" == ios-device ]]; then prefix="$source_dir/third_party/openssl-3.5.7/prebuilt/ios-arm64"; fi
    ;;
  android|android-arm64)
    ndk="$ANDROID_HOME/ndk/29.0.14206865"
    sdkmanager "ndk;29.0.14206865" >/dev/null
    archive="$RUNNER_TEMP/openssl-3.5.7.tar.gz"
    curl -fsSL --retry 3 https://github.com/openssl/openssl/releases/download/openssl-3.5.7/openssl-3.5.7.tar.gz -o "$archive"
    echo "a8c0d28a529ca480f9f36cf5792e2cd21984552a3c8e4aa11a24aa31aeac98e8  $archive" | sha256sum -c -
    openssl_source="$RUNNER_TEMP/openssl-android-src"
    prefix="$RUNNER_TEMP/android-openssl"
    mkdir "$openssl_source"
    tar xzf "$archive" --strip-components=1 -C "$openssl_source"
    (cd "$openssl_source"
     export ANDROID_NDK_ROOT="$ndk" PATH="$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin:$PATH"
     target=android-x86_64
     if [[ "$platform" == android-arm64 ]]; then target=android-arm64; fi
     ./Configure "$target" -D__ANDROID_API__=28 no-shared no-tests no-ui-console --libdir=lib --prefix="$prefix"
     make -j4 build_libs && make install_dev)
    ;;
  *) exit 2 ;;
esac
test -s "$prefix/libcrypto.a" || test -s "$prefix/lib/libcrypto.a"
echo "OPENSSL_PREFIX=$prefix" >> "$GITHUB_ENV"
