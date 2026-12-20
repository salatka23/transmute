#!/bin/sh
# Install only the tools needed to build freestanding AMD64 test images.
# Digest from the LLVM project's llvmorg-21.1.8 GitHub release asset.
set -eu
cd "$(dirname "$0")/../.."
test "$(uname -sm)" = 'Darwin arm64' || { echo 'Use a native Apple Silicon shell' >&2; exit 1; }
root=artifacts/tools/llvm
if test -x "$root/bin/clang" && test -x "$root/bin/lld-link" &&
   test -x "$root/bin/llvm-dlltool" && test -x "$root/bin/llvm-readobj" &&
   test -x "$root/bin/llvm-objdump"; then
    "$root/bin/clang" --version
    exit 0
fi
version=21.1.8
name=LLVM-$version-macOS-ARM64
sha256=b95bdd32a33a81ee4d40363aaeb26728a26783fcef26a4d80f65457433ea4669
mkdir -p artifacts/tools
stage=$(mktemp -d artifacts/tools/llvm-install.XXXXXX)
trap 'rm -rf "$stage"' EXIT
curl -fLSs --retry 3 "https://github.com/llvm/llvm-project/releases/download/llvmorg-$version/$name.tar.xz" -o "$stage/llvm.tar.xz"
echo "$sha256  $stage/llvm.tar.xz" | shasum -a 256 -c -
tar -xJf "$stage/llvm.tar.xz" -C "$stage" \
    "$name/bin/clang" "$name/bin/clang-21" "$name/bin/lld" "$name/bin/lld-link" \
    "$name/bin/llvm-ar" "$name/bin/llvm-objdump" "$name/bin/llvm-readobj" \
    "$name/bin/llvm-dlltool" "$name/lib/clang/21/include"
"$stage/$name/bin/clang" --version
"$stage/$name/bin/lld-link" --version
test ! -e "$root" || { echo "Existing incomplete installation at $root" >&2; exit 1; }
mv "$stage/$name" "$root"
