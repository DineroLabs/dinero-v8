#!/usr/bin/env bash
set -euo pipefail

# Rebuild wallet, installer and compatibility icons from the two approved SVGs.
# Only this maintainer tool needs Qt6Svg, pkg-config and ImageMagick.
cd "$(dirname "$0")/.."
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
primary=resources/branding/dinero-coin.svg
small=resources/branding/symbols/dinero-symbol-small.svg
pkg-config --exists Qt6Svg
command -v magick >/dev/null
# shellcheck disable=SC2046
"${CXX:-c++}" -std=c++17 scripts/render-dinero-icon.cpp $(pkg-config --cflags --libs Qt6Svg) \
    -Wl,-rpath,"$(pkg-config --variable=libdir Qt6Svg)" -o "$tmp/render"
for n in 16 24 32 48 64 128 152 256 512 1024; do
    svg="$primary"
    if ((n <= 24)); then svg="$small"; fi
    "$tmp/render" "$svg" "$n" "$tmp/$n.png"
done

cp "$primary" resources/icons/dinero_logo.svg
cp "$primary" resources/branding/symbols/dinero-symbol.svg
for dir in resources/DIN.iconset resources/icons/Dinero-Coin.iconset; do
    mkdir -p "$dir"
    for n in 16 32 128 256 512; do
        cp "$tmp/$n.png" "$dir/icon_${n}x${n}.png"
        cp "$tmp/$((2*n)).png" "$dir/icon_${n}x${n}@2x.png"
    done
done
for png in Dinero-Coin.png Dinero.png qt/Dinero-Coin-original.png qt/Dinero-Coin.png \
           qt/Dinero.png resources/icons/Dinero-Coin.png; do
    cp "$tmp/1024.png" "$png"
done
cp "$tmp/152.png" icons/Dinero-Coin.png
magick "$tmp"/{16,24,32,48,64,128,256}.png -strip qt/icons/dinero-qt.ico
cp qt/icons/dinero-qt.ico icons/Dinero-Coin.ico

if command -v iconutil >/dev/null; then
    iconutil -c icns resources/DIN.iconset -o "$tmp/Dinero.icns"
    for icns in qt/icons/Dinero.icns qt/Dinero.icns icons/Dinero.icns resources/DIN.icns \
                resources/DINERO_MINER.icns resources/Dinero-Coin.icns resources/icons/Dinero-Coin.icns; do
        cp "$tmp/Dinero.icns" "$icns"
    done
else
    echo "Run this script on macOS with iconutil to refresh ICNS files." >&2
fi
