#!/bin/sh
# Host Vulkan driver for the built-in vulkan-1.dll: the official MoltenVK
# release (Apache-2.0) from KhronosGroup/MoltenVK, pinned by SHA-256, plus the
# matching Vulkan registry (vk.xml, Apache-2.0 OR MIT) that
# tools/vulkan/gen_vulkan.py reads. Nothing here is committed or installed;
# the runner dlopens libMoltenVK.dylib from this directory or from
# TRANSMUTE_MOLTENVK.
#
# Usage: scripts/win64/fetch-moltenvk.sh
set -eu
cd "$(dirname "$0")/../.."
dir=artifacts/tools/moltenvk
version=1.4.2
tar_sha256=f95765a6229cb7b915990a2890ce12ebe36a730b021545d3d52ae69ce4c4024e
dylib_sha256=aef00b13bcc808adf15b85bef9ae67393d92be7ed5dfe41cad16fa809e4a4c5f
# MoltenVK 1.4.2 ships Vulkan headers 1.4.357.
headers=1.4.357
xml_sha256=264d0d7350e37d70c82407fb430d085040fc01a9a961d43dec8c2d6ed1dfd183
mkdir -p "$dir"
fetch() { # url sha256 output
    if test ! -f "$3"; then
        curl -fsSL --retry 3 --proto '=https' --proto-redir '=https' "$1" -o "$3.part"
        echo "$2  $3.part" | shasum -a 256 -c - >/dev/null
        mv "$3.part" "$3"
    fi
    echo "$2  $3" | shasum -a 256 -c - >/dev/null
}
fetch "https://github.com/KhronosGroup/MoltenVK/releases/download/v$version/MoltenVK-macos.tar" \
    "$tar_sha256" "$dir/MoltenVK-macos-$version.tar"
fetch "https://raw.githubusercontent.com/KhronosGroup/Vulkan-Headers/v$headers/registry/vk.xml" \
    "$xml_sha256" "$dir/vk-$headers.xml"
if test ! -f "$dir/$version/.complete"; then
    rm -rf "$dir/$version"
    stage=$(mktemp -d "$dir/stage.XXXXXX")
    trap 'rm -rf "$stage"' EXIT
    tar -xf "$dir/MoltenVK-macos-$version.tar" -C "$stage" \
        MoltenVK/MoltenVK/dynamic/dylib/macOS/libMoltenVK.dylib MoltenVK/LICENSE
    mkdir -p "$dir/$version"
    mv "$stage/MoltenVK/MoltenVK/dynamic/dylib/macOS/libMoltenVK.dylib" "$stage/MoltenVK/LICENSE" "$dir/$version/"
    touch "$dir/$version/.complete"
fi
if test -n "$dylib_sha256"; then
    echo "$dylib_sha256  $dir/$version/libMoltenVK.dylib" | shasum -a 256 -c - >/dev/null
fi
ln -sfn "$version" "$dir/current"
ln -sfn "vk-$headers.xml" "$dir/vk.xml"
echo "MoltenVK $version: $PWD/$dir/current/libMoltenVK.dylib"
