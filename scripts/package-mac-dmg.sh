#!/usr/bin/env bash
# Builds RinCast.app, ad-hoc signs it, and writes a drag-and-drop DMG.
#
#   scripts/package-mac-dmg.sh [--arch universal|arm64|x86_64] [--config Release|Debug]
#                              [--build-dir DIR] [--out-dir DIR] [--skip-build]
#
# The DMG holds RinCast.app, an alias to /Applications, a branded background and
# a short Gatekeeper note. Signing is ad-hoc (codesign -s -): there is no
# Developer ID on CI. The CLI streamer is still built for scripts and tests.
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: scripts/package-mac-dmg.sh [options]

  --arch ARCH          universal (default), arm64 or x86_64
  --config CONFIG      Release (default) or Debug
  --build-dir DIR      CMake build folder (default: build-mac/)
  --out-dir DIR        where the DMG goes (default: dist/)
  --skip-build         package an already-built RinCast.app
EOF
}

die() { echo "package-mac-dmg.sh: $*" >&2; exit 1; }

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
arch=universal
config=Release
build_dir="$root/build-mac"
out_dir="$root/dist"
skip_build=0

while (($#)); do
    case "$1" in
        --arch)        arch=${2:?--arch needs a value}; shift 2 ;;
        --config)      config=${2:?--config needs a value}; shift 2 ;;
        --build-dir)   build_dir=${2:?--build-dir needs a value}; shift 2 ;;
        --out-dir)     out_dir=${2:?--out-dir needs a value}; shift 2 ;;
        --skip-build)  skip_build=1; shift ;;
        -h|--help)     usage; exit 0 ;;
        *)             die "unknown option: $1" ;;
    esac
done

case "$arch" in
    universal) arch_flags='arm64;x86_64'; label=universal ;;
    arm64|x86_64) arch_flags=$arch; label=$arch ;;
    *) die "--arch must be universal, arm64 or x86_64" ;;
esac
[[ $config == Release || $config == Debug ]] || die "--config must be Release or Debug"

version=$(head -n 1 "$root/VERSION" | tr -d '[:space:]')
[[ $version =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || die "VERSION must be major.minor.patch, got '$version'"

need_assets=0
for f in RinCast.icns AppIcon-512.png MenuBarIcon.png MenuBarIcon@2x.png dmg-background.png; do
    [[ -f $root/pc/mac/ui/$f ]] || need_assets=1
done
if ((need_assets)); then
    python3 -c "import PIL" 2>/dev/null || die "pc/mac/ui assets missing and Pillow is not installed (pip install pillow)"
    python3 "$root/scripts/make-mac-assets.py"
fi

if ((!skip_build)); then
    echo "== RinCast $version: RinCast.app ($label, $config)"
    cmake -S "$root/pc/mac" -B "$build_dir" \
        -DCMAKE_BUILD_TYPE="$config" \
        "-DCMAKE_OSX_ARCHITECTURES=$arch_flags" \
        -DCMAKE_OSX_DEPLOYMENT_TARGET=12.3 \
        -DRINCAST_CORE_TESTS=ON \
        -DRINCAST_MAC_APP=ON
    cmake --build "$build_dir" --config "$config" --parallel
fi

app_src="$build_dir/RinCast.app"
cli="$build_dir/rincast-streamer"
[[ -d $app_src ]] || die "$app_src was not built"
[[ -x $cli ]] || die "$cli was not built"
[[ -x $app_src/Contents/MacOS/RinCast ]] || die "$app_src is missing its executable"

if [[ $arch == universal ]]; then
    slices=$(lipo -info "$app_src/Contents/MacOS/RinCast")
    for slice in arm64 x86_64; do
        [[ $slices == *"$slice"* ]] || die "RinCast.app has no $slice slice"
    done
    echo "== $slices"
fi

if [[ $arch == universal || $arch == "$(uname -m)" ]]; then
    echo "== AXRB bridge tests"
    "$build_dir/axrb-tests/rincast-axrb-tests"
fi

echo "== Checking the app links only system libraries"
if otool -L "$app_src/Contents/MacOS/RinCast" | grep -E '/opt/homebrew|/usr/local/opt|/usr/local/Cellar' ; then
    die "RinCast.app links a non-system library; bundle it or stop linking it"
fi

stage="$build_dir/dmg-stage"
rm -rf "$stage"
mkdir -p "$stage/.background"
# ditto keeps the bundle's resource forks, signature and extended attributes.
ditto "$app_src" "$stage/RinCast.app"
cp "$root/pc/mac/ui/dmg-background.png" "$stage/.background/background.png"
cp "$root/pc/mac/ui/HowToOpen.txt" "$stage/How to open RinCast.txt"
cp "$root/LICENSE" "$stage/LICENSE.txt"

echo "== Ad-hoc signing RinCast.app"
codesign --force --deep --sign - --timestamp=none "$stage/RinCast.app"
codesign --verify --verbose=2 "$stage/RinCast.app"

# Applications alias (classic DMG). Fall back to a symlink if Finder cannot help.
make_applications_alias() {
    local dest=$1
    if osascript >/dev/null 2>&1 <<EOF
tell application "Finder"
  set destFolder to POSIX file "$dest" as alias
  make new alias file at destFolder to POSIX file "/Applications" with properties {name:"Applications"}
end tell
EOF
    then
        return 0
    fi
    ln -s /Applications "$dest/Applications"
}

make_applications_alias "$stage"

rw_dmg="$build_dir/RinCast-rw.dmg"
mkdir -p "$out_dir"
dmg_path="$out_dir/RinCast-$version-macos-$label.dmg"
rm -f "$rw_dmg" "$dmg_path"

echo "== Creating a read-write disk image"
hdiutil create -volname "RinCast" -srcfolder "$stage" -ov -format UDRW -fs HFS+ "$rw_dmg" >/dev/null

# Unmount leftovers so the new volume is named RinCast, which Finder addresses.
for leftover in /Volumes/RinCast /Volumes/RinCast\ *; do
    [[ -d $leftover ]] || continue
    hdiutil detach "$leftover" -quiet || hdiutil detach "$leftover" -force -quiet || true
done

# Mount at /Volumes/RinCast so Finder can address the disk by name.
attach_out=$(hdiutil attach -readwrite -noverify -noautoopen "$rw_dmg")
echo "$attach_out"
mount_dir=$(echo "$attach_out" | sed -n 's/.*\(\/Volumes\/.*\)$/\1/p' | head -n 1)
[[ -n $mount_dir && -d $mount_dir ]] || die "could not mount $rw_dmg"
cleanup_mount() {
    hdiutil detach "$mount_dir" -quiet || hdiutil detach "$mount_dir" -force -quiet || true
}
trap cleanup_mount EXIT

layout_with_finder() {
    osascript <<EOF
tell application "Finder"
  tell disk "RinCast"
    open
    delay 0.5
    set current view of container window to icon view
    set toolbar visible of container window to false
    set statusbar visible of container window to false
    set the bounds of container window to {180, 80, 900, 540}
    set opts to the icon view options of container window
    set arrangement of opts to not arranged
    set icon size of opts to 128
    set background picture of opts to file ".background:background.png"
    set position of item "RinCast.app" of container window to {170, 230}
    set position of item "Applications" of container window to {550, 230}
    try
      set position of item "How to open RinCast.txt" of container window to {360, 400}
    end try
    try
      set statusbar visible of container window to false
    end try
    close
    open
    delay 0.5
    close
  end tell
end tell
EOF
}

echo "== Laying out the DMG window"
if layout_with_finder; then
    echo "Finder layout applied"
else
    echo "Finder layout unavailable; writing .DS_Store directly"
    python3 -c "import ds_store, mac_alias" 2>/dev/null || python3 -m pip install --user ds-store mac-alias
    PYTHONPATH="${PYTHONPATH:-}:$HOME/.local/lib/python3.14/site-packages:$HOME/Library/Python/3.14/lib/python/site-packages" \
        python3 "$root/scripts/layout-dmg.py" "$mount_dir"
fi

# Hide helper files from the default Finder view so the window is the classic
# two-icon drag-and-drop layout. The Gatekeeper note stays on the volume.
if command -v SetFile >/dev/null; then
    SetFile -a V "$mount_dir/.background" || true
    SetFile -a V "$mount_dir/.DS_Store" 2>/dev/null || true
    SetFile -a V "$mount_dir/How to open RinCast.txt" 2>/dev/null || true
    SetFile -a V "$mount_dir/LICENSE.txt" 2>/dev/null || true
fi
# Drop the read-me icon from the visible layout; keep the file on the volume.
rm -f "$mount_dir/.fseventsd/no_log" 2>/dev/null || true
sync
cleanup_mount
trap - EXIT

echo "== Compressing"
hdiutil convert "$rw_dmg" -format UDZO -imagekey zlib-level=9 -o "$dmg_path" >/dev/null
rm -f "$rw_dmg"

echo "== $dmg_path"
ls -lh "$dmg_path"
