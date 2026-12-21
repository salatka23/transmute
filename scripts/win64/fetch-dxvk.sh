#!/bin/sh
# DXVK (zlib license) for the opt-in `--d3d dxvk` route: the official x64
# release DLLs (d3d9, d3d10core, d3d11, dxgi, d3d8) from doitsujin/dxvk,
# pinned by SHA-256. For 3.2.1 and 2.7.1 the pins equal the digests GitHub
# records for the release assets; older releases predate those digests and
# are pinned to the archives fetched on 2026-12-21.
# They are loaded unmodified as guest DLLs over the built-in vulkan-1.dll.
# Nothing here is committed; the default Direct3D route stays built in.
#
# Usage: scripts/win64/fetch-dxvk.sh [version]
set -eu
cd "$(dirname "$0")/../.."
dir=artifacts/win64/dxvk
version=${1:-3.2.1}
case "$version" in
3.2.1) sha256=18798917339c189a6b310f7f72a52fb85bbffc3b2c947b7934b5d271e522405c ;;
2.7.1) sha256=d85ce7c79f57ecd765aaa1b9e7007cb875e6fde9f6d331df799bce73d513ce87 ;;
2.3.1) sha256=c51416d873ced17a6a52d1fb288f887148e9ab7841f25233b6aae24853956d2c ;;
2.0) sha256=3852f8b4a0c23fd723c9ce06ba8c36d8f84d891755a5d00bec1cd7f609a62477 ;;
1.10.3) sha256=8d1a3c912761b450c879f98478ae64f6f6639e40ce6848170a0f6b8596fd53c6 ;;
*) echo "fetch-dxvk.sh: no pinned SHA-256 for DXVK $version" >&2; exit 2 ;;
esac
archive="$dir/dxvk-$version.tar.gz"
mkdir -p "$dir"
if test ! -f "$archive"; then
    curl -fsSL --retry 3 --proto '=https' --proto-redir '=https' \
        "https://github.com/doitsujin/dxvk/releases/download/v$version/dxvk-$version.tar.gz" -o "$archive.part"
    echo "$sha256  $archive.part" | shasum -a 256 -c - >/dev/null
    mv "$archive.part" "$archive"
fi
echo "$sha256  $archive" | shasum -a 256 -c - >/dev/null
if test ! -f "$dir/$version/.complete"; then
    rm -rf "$dir/$version"
    stage=$(mktemp -d "$dir/stage.XXXXXX")
    trap 'rm -rf "$stage"' EXIT
    tar -xzf "$archive" -C "$stage" "dxvk-$version/x64"
    mkdir -p "$dir/$version"
    mv "$stage/dxvk-$version/x64/"*.dll "$dir/$version/"
    touch "$dir/$version/.complete"
fi
# The newest release is the default route; older ones stay side by side
# for `--d3d dxvk=artifacts/win64/dxvk/<version>`.
if test "$version" = 3.2.1 || test ! -e "$dir/current"; then ln -sfn "$version" "$dir/current"; fi
echo "DXVK $version: $PWD/$dir/$version ($(cd "$dir/$version" && echo *.dll))"
