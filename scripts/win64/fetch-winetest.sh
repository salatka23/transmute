#!/bin/sh
# Build Wine's conformance test programs (<dll>_test.exe) as Windows x64 PE
# images. Transmute runs them unmodified, as black boxes, through
# scripts/win64/winetest.py.
#
# Inputs are pinned by SHA-256: the official Wine source release from
# dl.winehq.org, GNU Bison (Wine needs 3.0 or newer, macOS ships 2.3) and the
# LLVM release from bootstrap-llvm.sh. The host compiler (Xcode command-line
# tools), make, flex and m4 come from macOS. Only Wine's build tools (winebuild,
# widl, wrc, winegcc, makedep), its import libraries and the test programs are
# built; Wine itself is not. Everything stays under the ignored
# artifacts/win64/winetest directory and nothing from Wine is committed.
#
# Usage: scripts/win64/fetch-winetest.sh [dll ...]
#   With no arguments every test program is built. Names are directories
#   below dlls/ or programs/ in the Wine tree (kernel32, ntdll, cmd) or test
#   program names without _test.exe (cmd.exe).
#   WINETEST_JOBS sets make's job count (default 1).
set -eu
cd "$(dirname "$0")/../.."
repo=$PWD
test "$(uname -sm)" = 'Darwin arm64' || { echo 'Use a native Apple Silicon shell' >&2; exit 1; }

wine_version=11.0
wine_sha256=c07a6857933c1fc60dff5448d79f39c92481c1e9db5aa628db9d0358446e0701
bison_version=3.8.2
bison_sha256=9bba0214ccf7f1079c5d59210045227bcf619519840ebfa80cd3849cff5a5bf2
jobs=${WINETEST_JOBS:-1}

top=artifacts/win64/winetest
mkdir -p "$top/download" "$top/src" "$top/build" "$top/tools"
top=$repo/$top

fetch() { # sha256 file url [mirror...]
    sha=$1 file=$2
    shift 2
    if test -f "$top/download/$file" &&
       echo "$sha  $top/download/$file" | shasum -a 256 -c - >/dev/null 2>&1; then
        return
    fi
    stage=$(mktemp "$top/download/partial.XXXXXX")
    for url in "$@"; do
        if curl -fsSL --retry 2 --connect-timeout 20 --proto '=https' --proto-redir '=https' "$url" -o "$stage" &&
           echo "$sha  $stage" | shasum -a 256 -c - >/dev/null; then
            mv "$stage" "$top/download/$file"
            return
        fi
    done
    rm -f "$stage"
    echo "cannot fetch $file" >&2
    return 1
}

# Pinned LLVM: clang targets x86_64-windows, lld-link links, llvm-dlltool and
# llvm-ar make import libraries.
llvm=$repo/artifacts/tools/llvm/bin
test -x "$llvm/clang" || ./scripts/win64/bootstrap-llvm.sh
shim=$top/tools/llvm-shim
mkdir -p "$shim"
for tool in llvm-dlltool llvm-ar lld-link lld; do ln -sf "$llvm/$tool" "$shim/$tool"; done
ln -sf "$llvm/llvm-ar" "$shim/llvm-ranlib"

# GNU Bison for Wine's generated parsers.
if ! test -x "$top/tools/bin/bison" ||
   ! "$top/tools/bin/bison" --version | grep -q "$bison_version"; then
    fetch "$bison_sha256" "bison-$bison_version.tar.xz" \
        "https://ftpmirror.gnu.org/bison/bison-$bison_version.tar.xz" \
        "https://mirrors.kernel.org/gnu/bison/bison-$bison_version.tar.xz" \
        "https://ftp.gnu.org/gnu/bison/bison-$bison_version.tar.xz"
    rm -rf "$top/build/bison"
    mkdir -p "$top/build/bison"
    tar -xJf "$top/download/bison-$bison_version.tar.xz" -C "$top/build/bison"
    (cd "$top/build/bison/bison-$bison_version" &&
        ./configure --prefix="$top/tools" --disable-nls -q >/dev/null &&
        make -j"$jobs" -s >/dev/null && make install -s >/dev/null)
    rm -rf "$top/build/bison"
fi
PATH="$shim:$top/tools/bin:$PATH"
export PATH

# Wine source.
src=$top/src/wine-$wine_version
if ! test -f "$src/.complete"; then
    case $wine_version in
    *.0) series=$wine_version ;;     # stable releases have their own directory
    *) series=${wine_version%%.*}.x ;;
    esac
    fetch "$wine_sha256" "wine-$wine_version.tar.xz" \
          "https://dl.winehq.org/wine/source/$series/wine-$wine_version.tar.xz"
    rm -rf "$src"
    tar -xJf "$top/download/wine-$wine_version.tar.xz" -C "$top/src"
    touch "$src/.complete"
fi

# Configure only the PE side that tests need. Host libraries are all disabled
# so the result does not depend on what else is installed. Debug info stays
# (DWARF) to map crash addresses to test source lines; build paths are
# mapped and lld-link /Brepro drops timestamps so builds are repeatable.
build=$top/build/wine
config="wine=$wine_version bison=$bison_version llvm=$("$llvm/clang" --version | head -1)"
if ! test -f "$build/.configured" || test "$(cat "$build/.configured")" != "$config"; then
    rm -rf "$build"
    mkdir -p "$build"
    without=""
    for lib in x freetype gstreamer sdl vulkan opencl pcap gnutls cups coreaudio capi krb5 \
               gphoto sane usb netapi pcsclite unwind inotify dbus v4l2 wayland opengl \
               pulse alsa oss udev fontconfig ffmpeg gssapi ldap; do
        without="$without --without-$lib"
    done
    (cd "$build" &&
        "$src/configure" --enable-archs=x86_64 --with-mingw="$llvm/clang" --disable-win16 \
            $without CROSSCFLAGS="-g -O2 -ffile-prefix-map=$src=wine -ffile-prefix-map=$build=wine" \
            CROSSLDFLAGS="-Wl,-Brepro" >configure.log 2>&1) ||
        { tail -20 "$build/configure.log" >&2; exit 1; }
    echo "$config" >"$build/.configured"
fi

# Every test program the Makefile knows, optionally restricted to the named
# directories.
targets=$(grep -o '^[a-z0-9_./-]*/tests/x86_64-windows/[a-z0-9_.-]*_test\.exe:' "$build/Makefile" |
          tr -d : | sort -u)
if test $# -gt 0; then
    wanted=""
    for name in $*; do  # also accepts one space-separated argument
        match=$(echo "$targets" | grep -F -e "/$name/tests/" -e "/${name}_test.exe" || true)
        test -n "$match" || { echo "no Wine tests for $name" >&2; exit 1; }
        wanted="$wanted $match"
    done
    targets=$wanted
fi

# Keep going past a program that does not build; report it at the end.
start=$(date +%s)
(cd "$build" && make -k -j"$jobs" $targets >make.log 2>&1) || true
out=$top/bin
mkdir -p "$out"
built=0 failed=""
for target in $targets; do
    name=$(basename "$target")
    if test -f "$build/$target"; then
        cp "$build/$target" "$out/$name.partial"
        mv "$out/$name.partial" "$out/$name"
        built=$((built + 1))
    else
        failed="$failed $name"
    fi
done
(cd "$out" && ls *_test.exe | sort | xargs shasum -a 256) >"$out/SHA256SUMS"
echo "$config" >"$out/VERSION"
echo "built $built test programs in $(( $(date +%s) - start )) s into ${out#$repo/}"
if test -n "$failed"; then
    echo "did not build:$failed (see ${build#$repo/}/make.log)" >&2
fi
touch "$out/.complete"
