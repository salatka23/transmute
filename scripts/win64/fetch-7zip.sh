#!/bin/sh
# Fetch only the portable AMD64 command line program, never an installer.
# The archive digest is pinned to ip7z/7zip's official GitHub release.
set -eu
cd "$(dirname "$0")/../.."
dir=artifacts/win64/7zip
archive=7z2606-extra.7z
sha256=396c180f12d2247c24b0b1fcd482c6fc2a2700f61211ffede1061dd971f5e104
exe_sha256=dd3757f31c97e33776f2590317d4fb12f2da075db3dbb1e3f94d0f2a01d84ffa
mkdir -p "$dir/x64"
stage=$(mktemp -d "$dir/download.XXXXXX")
trap 'rm -rf "$stage"' EXIT
if test ! -f "$dir/$archive"; then
    curl -fsSL --retry 3 "https://github.com/ip7z/7zip/releases/download/26.06/$archive" -o "$stage/$archive"
    echo "$sha256  $stage/$archive" | shasum -a 256 -c -
    mv "$stage/$archive" "$dir/$archive"
fi
echo "$sha256  $dir/$archive" | shasum -a 256 -c -
tar -xOf "$dir/$archive" x64/7za.exe > "$stage/7za.exe"
echo "$exe_sha256  $stage/7za.exe" | shasum -a 256 -c -
if test ! -e "$dir/x64/7za.exe"; then mv "$stage/7za.exe" "$dir/x64/7za.exe"; fi
echo "$exe_sha256  $dir/x64/7za.exe" | shasum -a 256 -c -
