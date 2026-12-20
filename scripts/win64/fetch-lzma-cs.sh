#!/bin/sh
# The public LZMA SDK is an optional guest workload. Extract only its C#
# sources. No implementation from this archive is linked into Transmute.
set -eu
cd "$(dirname "$0")/../.."
dir=artifacts/win64/lzma-cs
sha=1d9da340870b12712e9068be178a4436fbad785486b62aed6e2aa88ea1e3bb65
mkdir -p "$dir"
stage=$(mktemp -d "$dir/download.XXXXXX")
trap 'rm -rf "$stage"' EXIT
file="$dir/lzma2606.7z"
if test ! -f "$file"; then
    curl -fsSL --retry 3 --proto '=https' --proto-redir '=https' \
        https://github.com/ip7z/7zip/releases/download/26.06/lzma2606.7z -o "$stage/sdk.7z"
    echo "$sha  $stage/sdk.7z" | shasum -a 256 -c -
    mv "$stage/sdk.7z" "$file"
fi
echo "$sha  $file" | shasum -a 256 -c -
/usr/bin/tar -xf "$file" -C "$stage" 'CS/7zip/*.cs'
test -f "$stage/CS/7zip/Compress/LzmaAlone/LzmaAlone.cs"
if test -e "$dir/CS"; then
    diff -qr "$stage/CS" "$dir/CS"
else
    mv "$stage/CS" "$dir/CS"
fi
