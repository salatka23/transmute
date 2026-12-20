#!/bin/sh
# Optional launch benchmarks. Use the same upstream releases as the PEs.
# https://www.sqlite.org/download.html (SHA3-256)
# https://nodejs.org/download/release/v24.24.0/SHASUMS256.txt
set -eu
cd "$(dirname "$0")/../.."
dir=artifacts/win64/bench
mkdir -p "$dir"
stage=$(mktemp -d "$dir/download.XXXXXX")
trap 'rm -rf "$stage"' EXIT

fetch() {
    archive=$1
    url=$2
    algorithm=$3
    checksum=$4
    member=$5
    output=$6
    digest=$7
    source="$dir/$archive"
    if test ! -f "$source"; then
        source="$stage/$archive"
        curl -fsSL --retry 3 --proto '=https' --proto-redir '=https' "$url/$archive" -o "$source"
    fi
    python3 -B - "$source" "$algorithm" "$checksum" <<'PY'
import hashlib
from pathlib import Path
import sys
if hashlib.new(sys.argv[2], Path(sys.argv[1]).read_bytes()).hexdigest() != sys.argv[3]:
    raise SystemExit("Incorrect ARM64 benchmark archive digest")
PY
    /usr/bin/tar -xOf "$source" "$member" > "$stage/$output"
    echo "$digest  $stage/$output" | shasum -a 256 -c -
    /usr/bin/lipo -verify_arch arm64 "$stage/$output"
    if test -f "$dir/$output"; then
        cmp "$stage/$output" "$dir/$output"
    else
        chmod 755 "$stage/$output"
        mv "$stage/$output" "$dir/$output"
    fi
    if test "$source" = "$stage/$archive"; then
        mv "$source" "$dir/$archive"
    fi
}
fetch sqlite-tools-osx-arm64-3550000.zip https://www.sqlite.org/2026 sha3_256 \
    0317daee1cd64cae4f4e2dd7b973ee5a1a2cb1cbdd070bfc8e14b86be36a0510 sqlite3 sqlite3 \
    795f7ab9f857e1d6189017f1cc3c5aa1f4866ab7691a2f7074e1371f03d806a3
fetch node-v24.24.0-darwin-arm64.tar.xz https://nodejs.org/download/release/v24.24.0 sha256 \
    b44dda7ea8b483f634fc68905757ce3f75f20a52467d748a12dfc364eb605960 \
    node-v24.24.0-darwin-arm64/bin/node node \
    83f766c7d54f39f0f8f99bf6ae4364c1db505399c2fb270155d3d975d2789c37
