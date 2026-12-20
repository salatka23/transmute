#!/bin/sh
# Optional manual probe using Xcode/CLT 27. No changes to the runner,
# machine-wide settings, profiles or the keychain.
set -eu
source_dir=$(dirname "$0")
scratch=$(mktemp -d "$1/compat-probe.XXXXXX")
trap 'rm -rf "$scratch"' EXIT
xcrun clang++ -arch arm64 -std=c++20 -O2 -Wall -Wextra -Werror -pedantic \
    -c "$source_dir/compat_probe.cpp" -o "$scratch/probe.o"
xcrun clang++ -arch arm64 "$scratch/probe.o" -framework Security -framework CoreFoundation -o "$scratch/probe"
xcrun clang++ -arch arm64 "$scratch/probe.o" -framework Security -framework CoreFoundation \
    -Wl,-x86_64_layout_emulation -Wl,-pagezero_size,0x10000 -o "$scratch/layout"
echo 'Ad hoc'
"$scratch/probe" --layout "$scratch/layout"
for file in "$scratch/probe" "$scratch/layout"; do
    codesign --force --sign - --options runtime --entitlements "$source_dir/jit.entitlements" "$file"
    codesign --verify --strict "$file"
done
echo 'Hardened runtime with allow-jit'
"$scratch/probe" --layout "$scratch/layout"
