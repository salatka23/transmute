#!/bin/sh
# SQLite 3.55.0, Windows x64 CLI. The publisher lists the archive SHA3-256
# in the machine-readable PRODUCT records on https://www.sqlite.org/download.html.
set -eu
cd "$(dirname "$0")/../.."
dir=artifacts/win64/sqlite
archive=sqlite-tools-win-x64-3550000.zip
mkdir -p "$dir"
stage=$(mktemp -d "$dir/download.XXXXXX")
trap 'rm -rf "$stage"' EXIT
if test ! -f "$dir/$archive"; then
    curl -fsSL --retry 3 --proto '=https' --proto-redir '=https' \
        "https://www.sqlite.org/2026/$archive" -o "$stage/$archive"
fi
python3 -B - "$dir" "$stage" "$archive" <<'PY'
import hashlib
from pathlib import Path
import sys
import zipfile

root, stage, archive = map(Path, sys.argv[1:])
download = root / archive if (root / archive).exists() else stage / archive
digest = "44f171f4e6a60b71f07863c30047862cf0a0d0dc980e9db2c11bb14ed447d890"
if hashlib.sha3_256(download.read_bytes()).hexdigest() != digest:
    raise SystemExit("Incorrect SQLite tools ZIP digest")
with zipfile.ZipFile(download) as package:
    exe = package.read("sqlite3.exe")
if hashlib.sha256(exe).hexdigest() != "12fcfacba589ec810d824688074c7b5065e0f117378fc5a50a3816a9dc158b18":
    raise SystemExit("Incorrect Windows SQLite executable digest")
target = root / "sqlite3.exe"
if target.exists() and target.read_bytes() != exe:
    raise SystemExit(f"Unexpected file already present at {target}")
if download.parent == stage:
    download.rename(root / archive)
if not target.exists():
    temporary = stage / "sqlite3.exe"
    temporary.write_bytes(exe)
    temporary.rename(target)
print(f"{target}: OK")
PY
