#!/usr/bin/env bash
# Builds the Linux streamer (pc/linux) and packs RinCast-<version>-linux-x64-preview.tar.gz into
# dist/. A preview: it can't stream a desktop or VR yet, see docs/LINUX.md, which also lists the
# packages it needs.
#
#   scripts/build-linux.sh
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
build="$root/build/linux"
version=$(head -n 1 "$root/VERSION" | tr -d '[:space:]')
case "$(uname -m)" in
    x86_64)  arch=x64 ;;
    aarch64) arch=arm64 ;;
    *)       arch=$(uname -m) ;;
esac

cmake -S "$root/pc/linux" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build "$build"

# A single RinCast/ folder, like the other packages.
stage="$build/package"
rm -rf "$stage"
mkdir -p "$stage/RinCast" "$root/dist"
cp -r "$build/rincast-streamer" "$build/ui" "$stage/RinCast/"
cp "$root/docs/LINUX.md" "$stage/RinCast/README.md"
cp "$root/LICENSE" "$root/THIRD_PARTY_NOTICES.md" "$root/VERSION" "$stage/RinCast/"
package="$root/dist/RinCast-$version-linux-$arch-preview.tar.gz"
tar -C "$stage" -czf "$package" RinCast
echo "== $package"
