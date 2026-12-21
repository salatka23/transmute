#!/bin/sh
# Official Windows x64 releases of common command-line programs. None of
# them is part of the test suite's own fixtures; together they measure
# compatibility with unmodified MSVC, MinGW, Rust, Go and TinyCC binaries.
# Each archive is pinned by SHA-256 and unpacked into an ignored directory.
set -eu
cd "$(dirname "$0")/../.."
dir=artifacts/win64/survey
mkdir -p "$dir"

fetch() { # name url sha256 kind
    name=$1 url=$2 sha=$3 kind=$4
    if test -f "$dir/$name/.complete"; then return; fi
    stage=$(mktemp -d "$dir/download.XXXXXX")
    curl -fsSL --retry 3 --proto '=https' --proto-redir '=https' "$url" -o "$stage/payload"
    echo "$sha  $stage/payload" | shasum -a 256 -c - >/dev/null
    rm -rf "$dir/$name"
    mkdir -p "$stage/out"
    case $kind in
    zip) tar -xf "$stage/payload" -C "$stage/out" ;;
    exe) mv "$stage/payload" "$stage/out/$5" ;;
    esac
    mv "$stage/out" "$dir/$name"
    rm -rf "$stage"
    touch "$dir/$name/.complete"
    echo "fetched $name"
}

gh=https://github.com
fetch jq "$gh/jqlang/jq/releases/download/jq-1.7.1/jq-windows-amd64.exe" \
    7451fbbf37feffb9bf262bd97c54f0da558c63f0748e64152dd87b0a07b6d6ab exe jq.exe
fetch fd "$gh/sharkdp/fd/releases/download/v10.2.0/fd-v10.2.0-x86_64-pc-windows-msvc.zip" \
    92ac9e6b0a0c6ecdab638ffe210dc786403fff4c66373604cf70df27be45e4fe zip
fetch bat "$gh/sharkdp/bat/releases/download/v0.24.0/bat-v0.24.0-x86_64-pc-windows-msvc.zip" \
    1aa3733479d5980cb58c2b06aca06cf19ff377e85622f96549f8849f47f9f486 zip
fetch busybox https://frippery.org/files/busybox/busybox-w64-FRP-6354-g5f09fb446.exe \
    95343c871869cc0ab57ecec26b2f9af0370eb9c954f7e5ddd017163e4e0d09a0 exe busybox64.exe
fetch fzf "$gh/junegunn/fzf/releases/download/v0.56.3/fzf-0.56.3-windows_amd64.zip" \
    90ab81ada960160d5c5fa9ce260810a5f664c15f1567d20072645fe3d22ffc9a zip
fetch yq "$gh/mikefarah/yq/releases/download/v4.44.6/yq_windows_amd64.zip" \
    e50fe9915736528ed555ff91d1e2a62d447d3044f0b7ebdcccd6822d4a9d2f72 zip
fetch curl https://curl.se/windows/dl-8.24.0_3/curl-8.24.0_3-win64-mingw.zip \
    bb0c8b1cfd86738ec66486a307f03b3cdeb0ec22483136e108816a391d5840a5 zip
fetch python312 https://www.python.org/ftp/python/3.12.8/python-3.12.8-embed-amd64.zip \
    8d3f33be9eb810f23c102f08475af2854e50484b8e4e06275e937be61ce3d2fb zip
fetch tcc https://download.savannah.gnu.org/releases/tinycc/tcc-0.9.27-win64-bin.zip \
    34a721949a2583fdff725312da092fa0f5f1f284b702e6f811c6954714faabb2 zip
fetch uv "$gh/astral-sh/uv/releases/download/0.5.11/uv-x86_64-pc-windows-msvc.zip" \
    3e8203e6434b45427f20824419f8d8d53f970a76d94ccdcad07f8498fa01a9d0 zip
fetch zstd "$gh/facebook/zstd/releases/download/v1.5.6/zstd-v1.5.6-win64.zip" \
    7b4eff6719990e38aca93a4844c2e86a1935090625c4611f7e89675e999c56cc zip
fetch hyperfine "$gh/sharkdp/hyperfine/releases/download/v1.19.0/hyperfine-v1.19.0-x86_64-pc-windows-msvc.zip" \
    3e488eea6d930f54a43b1b2c8c01226286c7c01b5ba7211d7beb9029918a616c zip
fetch delta "$gh/dandavison/delta/releases/download/0.18.2/delta-0.18.2-x86_64-pc-windows-msvc.zip" \
    6ea59864091b4cfca89d9ee38388ff1a3ccdc8244b6e1cdd5201259de89b0b06 zip
echo "survey programs ready in $dir"
