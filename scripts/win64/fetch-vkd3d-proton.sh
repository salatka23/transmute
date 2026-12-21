#!/bin/sh
# vkd3d-proton (LGPL-2.1) for the opt-in `--d3d vkd3d` route: the official
# x64 release DLLs (d3d12, d3d12core) from HansKristian-Work/vkd3d-proton,
# pinned by SHA-256 (the digest GitHub records for the release asset).
# They are loaded unmodified as guest DLLs over the built-in vulkan-1.dll and
# are never committed or redistributed. Needs zstd to unpack.
#
# Usage: scripts/win64/fetch-vkd3d-proton.sh [version]
set -eu
cd "$(dirname "$0")/../.."
dir=artifacts/win64/vkd3d-proton
version=${1:-3.2}
case "$version" in
3.2) sha256=48c7bec7ce0846d045d97998a66a9d1a34bc7643ef6dae75a3cb81e810d08d9b ;;
*) echo "fetch-vkd3d-proton.sh: no pinned SHA-256 for vkd3d-proton $version" >&2; exit 2 ;;
esac
archive="$dir/vkd3d-proton-$version.tar.zst"
mkdir -p "$dir"
if test ! -f "$archive"; then
    curl -fsSL --retry 3 --proto '=https' --proto-redir '=https' \
        "https://github.com/HansKristian-Work/vkd3d-proton/releases/download/v$version/vkd3d-proton-$version.tar.zst" \
        -o "$archive.part"
    echo "$sha256  $archive.part" | shasum -a 256 -c - >/dev/null
    mv "$archive.part" "$archive"
fi
echo "$sha256  $archive" | shasum -a 256 -c - >/dev/null
if test ! -f "$dir/$version/.complete"; then
    command -v zstd >/dev/null || { echo "fetch-vkd3d-proton.sh: zstd is required" >&2; exit 1; }
    rm -rf "$dir/$version"
    stage=$(mktemp -d "$dir/stage.XXXXXX")
    trap 'rm -rf "$stage"' EXIT
    zstd -dcq "$archive" | tar -xf - -C "$stage" "vkd3d-proton-$version/x64"
    mkdir -p "$dir/$version"
    mv "$stage/vkd3d-proton-$version/x64/"*.dll "$dir/$version/"
    touch "$dir/$version/.complete"
fi
ln -sfn "$version" "$dir/current"
echo "vkd3d-proton $version: $PWD/$dir/current ($(cd "$dir/current" && echo *.dll))"
