#!/bin/sh
# Pinned open-source 7-Zip setup package. Only run it inside the Windows guest.
set -eu
cd "$(dirname "$0")/../.."
dir=artifacts/win64/7zip
name=7z2606-x64.exe
digest=9b697f65ecc2d9b0152f5ee96d72dde522a7827690349d9307935dacf40f42ec
mkdir -p "$dir"
if test ! -f "$dir/$name"; then
    stage=$(mktemp -d "$dir/download.XXXXXX")
    trap 'rm -rf "$stage"' EXIT
    curl -fsSL --retry 3 --proto '=https' --proto-redir '=https' \
        "https://github.com/ip7z/7zip/releases/download/26.06/$name" -o "$stage/$name"
    echo "$digest  $stage/$name" | shasum -a 256 -c -
    mv "$stage/$name" "$dir/$name"
fi
echo "$digest  $dir/$name" | shasum -a 256 -c -
