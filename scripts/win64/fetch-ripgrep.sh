#!/bin/sh
# Official Windows x64 release. Pin the published archive digest and its
# executable separately so the test accepts only the expected guest.
set -eu
cd "$(dirname "$0")/../.."
dir=artifacts/win64/ripgrep
version=16.0.0
base=ripgrep-$version-x86_64-pc-windows-msvc
archive_sha256=f418ae83e63046a94a7b5f3a44bf3a169f66e689164856ecee02547131c73931
exe_sha256=a140ac0ec5346e6aa59e13bdb09f001237632bafcede54c13b885e08efcecf64
mkdir -p "$dir"
if test ! -f "$dir/rg.exe"; then
    stage=$(mktemp -d "$dir/download.XXXXXX")
    trap 'rm -rf "$stage"' EXIT
    curl -fsSL --retry 3 --proto '=https' --proto-redir '=https' \
        "https://github.com/BurntSushi/ripgrep/releases/download/$version/$base.zip" -o "$stage/$base.zip"
    echo "$archive_sha256  $stage/$base.zip" | shasum -a 256 -c -
    tar -xOf "$stage/$base.zip" "$base/rg.exe" > "$stage/rg.exe"
    echo "$exe_sha256  $stage/rg.exe" | shasum -a 256 -c -
    mv "$stage/rg.exe" "$dir/rg.exe"
fi
echo "$exe_sha256  $dir/rg.exe" | shasum -a 256 -c -
