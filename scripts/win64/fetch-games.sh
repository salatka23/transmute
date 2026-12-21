#!/bin/sh
# Free and open-source Windows x64 games and 3D programs for the graphics
# corpus. None of them is a test fixture; they measure how far unmodified
# OpenGL, Vulkan, Direct3D, SDL2 and GDI renderers get through Transmute.
# Every archive is pinned by SHA-256, cached in artifacts/win64/games/dl and
# unpacked into an ignored directory. Nothing here is committed.
#
# The MoltenVK release (Apache-2.0) is the host Vulkan portability driver
# that the guest vulkan-1.dll loads with dlopen. It is never installed.
#
# Usage: scripts/win64/fetch-games.sh [--prefix DIR]
# With --prefix, also copy each program to DIR/Apps/<name> so that it can be
# launched as C:\Apps\<name>\... (the runner maps the prefix to drive C:).
set -eu
cd "$(dirname "$0")/../.."
dir=artifacts/win64/games
dl=$dir/dl
mkdir -p "$dl"

fetch() { # name url sha256 [subdir]
    name=$1 url=$2 sha=$3 sub=${4:-}
    file=$dl/$(basename "$url")
    if ! test -f "$file"; then
        curl -fsSL --retry 3 --proto '=https' --proto-redir '=https' "$url" -o "$file.part"
        mv "$file.part" "$file"
    fi
    echo "$sha  $file" | shasum -a 256 -c - >/dev/null
    if test -f "$dir/$name/.complete-$sha"; then return; fi
    stage=$(mktemp -d "$dir/stage.XXXXXX")
    case $file in
    *.zip|*.tar) tar -xf "$file" -C "$stage" ;;
    *) cp "$file" "$stage/" ;;
    esac
    mkdir -p "$dir/$name"
    if test -n "$sub"; then cp -R "$stage/$sub/." "$dir/$name/"; else cp -R "$stage/." "$dir/$name/"; fi
    rm -rf "$stage"
    touch "$dir/$name/.complete-$sha"
    echo "fetched $name"
}

gh=https://github.com
# Godot 4.3: --rendering-driver opengl3|vulkan|d3d12, --headless.
fetch godot "$gh/godotengine/godot/releases/download/4.3-stable/Godot_v4.3-stable_win64.exe.zip" \
    8f2c75b734bd956027ae3ca92c41f78b5d5a255dacc0f20e4e3c523c545ad410
# GZDoom 4.14.2 (OpenGL 3.3+/Vulkan/GLES) and the Freedoom IWADs.
fetch gzdoom "$gh/ZDoom/gzdoom/releases/download/g4.14.2/gzdoom-4-14-2-windows.zip" \
    6d01c5bb48610cebfa9dfd0b7705a1e20bfd56032a74484ac256d8c4e3c51bee
fetch freedoom "$gh/freedoom/freedoom/releases/download/v0.13.0/freedoom-0.13.0.zip" \
    3f9b264f3e3ce503b4fb7f6bdcb1f419d93c7b546f4df3e874dd878db9688f59 freedoom-0.13.0
# Chocolate Doom 3.1.1: SDL2 renderer.
fetch chocolate-doom "$gh/chocolate-doom/chocolate-doom/releases/download/chocolate-doom-3.1.1/chocolate-doom-3.1.1-win64.zip" \
    58c34c61ae954493fce5ff01fd553898240a0de25658aa97b43ac9510c49581f
# DDNet 19.1: SDL2 with OpenGL 1.x/3.3 and Vulkan backends.
fetch ddnet https://ddnet.org/downloads/DDNet-19.1-win64.zip \
    02424d54fcb29a73beac39f0646244fd7f341e9114e633401b479676a1272829 DDNet-19.1-win64
# OpenTTD 14.1 with OpenGFX 7.1: GDI (win32) and OpenGL video drivers.
fetch openttd https://cdn.openttd.org/openttd-releases/14.1/openttd-14.1-windows-win64.zip \
    3db67e93afbf6cb46db0c1f0ec364fb28abb12ee867202b2c86775cf6a9eebf0 openttd-14.1-windows-win64
fetch opengfx https://cdn.openttd.org/opengfx-releases/7.1/opengfx-7.1-all.zip \
    928fcf34efd0719a3560cbab6821d71ce686b6315e8825360fba87a7a94d7846
# Blender 4.3.2 portable: --background Cycles CPU renders need no GPU.
fetch blender https://download.blender.org/release/Blender4.3/blender-4.3.2-windows-x64.zip \
    933a62a770c941e316535f893629ff106ddd2aa5a956f0081ec557439073d4f6 blender-4.3.2-windows-x64
# Host Vulkan portability driver (macOS dylib), Apache-2.0.
fetch moltenvk "$gh/KhronosGroup/MoltenVK/releases/download/v1.4.2/MoltenVK-macos.tar" \
    f95765a6229cb7b915990a2890ce12ebe36a730b021545d3d52ae69ce4c4024e MoltenVK

if test "${1:-}" = --prefix; then
    prefix=$2
    mkdir -p "$prefix/Apps"
    for app in godot gzdoom chocolate-doom ddnet openttd blender; do
        test -d "$prefix/Apps/$app" || cp -cR "$dir/$app" "$prefix/Apps/$app" 2>/dev/null ||
            cp -R "$dir/$app" "$prefix/Apps/$app"
    done
    for wad in freedoom1.wad freedoom2.wad; do
        cp "$dir/freedoom/$wad" "$prefix/Apps/gzdoom/" 2>/dev/null || true
        cp "$dir/freedoom/$wad" "$prefix/Apps/chocolate-doom/" 2>/dev/null || true
    done
    mkdir -p "$prefix/Apps/openttd/baseset"
    tar -xf "$dir/opengfx/"opengfx-*.tar -C "$prefix/Apps/openttd/baseset" 2>/dev/null || true
fi
echo "games ready in $dir"
