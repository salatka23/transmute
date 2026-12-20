#!/bin/sh
# The official standalone Windows x64 executable only. Digest published at
# https://nodejs.org/download/release/v24.24.0/SHASUMS256.txt
set -eu
cd "$(dirname "$0")/../.."
dir=artifacts/win64/node
version=24.24.0
sha256=48d1892809ac34d21aed7b21b3fbf6d6a4273b34a6637215e02f2d8fcefcb38e
mkdir -p "$dir"
if test ! -f "$dir/node.exe"; then
    stage=$(mktemp -d "$dir/download.XXXXXX")
    trap 'rm -rf "$stage"' EXIT
    curl -fsSL --retry 3 "https://nodejs.org/download/release/v$version/win-x64/node.exe" -o "$stage/node.exe"
    echo "$sha256  $stage/node.exe" | shasum -a 256 -c -
    mv "$stage/node.exe" "$dir/node.exe"
fi
echo "$sha256  $dir/node.exe" | shasum -a 256 -c -
