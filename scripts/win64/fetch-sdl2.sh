#!/bin/sh
# The official SDL 2 Windows x64 release (zlib licence). Its renderer's
# "direct3d" backend drives Direct3D 9 the way shipped games do, so the
# win64_m6_sdl_d3d9 test loads this unmodified SDL2.dll through the
# built-in d3d9.dll. The archive is pinned by SHA-256 and unpacked into an
# ignored directory; nothing from it is committed.
set -eu
cd "$(dirname "$0")/../.."
dir=artifacts/win64/sdl2
version=2.30.10
sha=eacb331e9ef8615f4d7039a55a83d192fb4983086b317592115bac16489b13f0
if test -f "$dir/.complete" && test "$(cat "$dir/.complete")" = "$version"; then
    echo "SDL $version ready in $dir"
    exit 0
fi
mkdir -p artifacts/win64
stage=$(mktemp -d artifacts/win64/sdl2.XXXXXX)
trap 'rm -rf "$stage"' EXIT
curl -fsSL --retry 3 --proto '=https' --proto-redir '=https' \
    "https://github.com/libsdl-org/SDL/releases/download/release-$version/SDL2-$version-win32-x64.zip" \
    -o "$stage/payload"
echo "$sha  $stage/payload" | shasum -a 256 -c - >/dev/null
mkdir "$stage/out"
tar -xf "$stage/payload" -C "$stage/out"
rm -rf "$dir"
mv "$stage/out" "$dir"
echo "$version" > "$dir/.complete"
echo "SDL $version ready in $dir"
