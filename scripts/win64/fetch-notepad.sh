#!/bin/sh
# Use the official portable x64 release. Never run its updater or plugins.
set -eu
cd "$(dirname "$0")/../.."
dir=artifacts/win64/notepad
version=8.9.9.1
archive=npp.$version.portable.x64.zip
sha256=cbcefa34677e10fe6dd19802f7d6b3b9860cd6de62afeaae7680e09c51b47779
exe_sha256=5518ad65f576b993c48da1878bda83a62f7a101d246aefab472379ca8800390c
mkdir -p "$dir"
stage=$(mktemp -d "$dir/download.XXXXXX")
trap 'rm -rf "$stage"' EXIT
if test ! -f "$dir/$archive"; then
    curl -fsSL --retry 3 "https://github.com/notepad-plus-plus/notepad-plus-plus/releases/download/v$version/$archive" -o "$stage/$archive"
    echo "$sha256  $stage/$archive" | shasum -a 256 -c -
    mv "$stage/$archive" "$dir/$archive"
fi
echo "$sha256  $dir/$archive" | shasum -a 256 -c -
for file in notepad++.exe disableNppAutoUpdate.xml doLocalConf.xml langs.model.xml stylers.model.xml; do
    tar -xOf "$dir/$archive" "$file" > "$stage/$file"
    if test ! -e "$dir/$file"; then mv "$stage/$file" "$dir/$file"; fi
done
echo "$exe_sha256  $dir/notepad++.exe" | shasum -a 256 -c -
