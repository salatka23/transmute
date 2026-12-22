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
# DirectDraw: the last GZDoom series with a DirectDraw software renderer
# (source available, but not all of it under a free licence), and Freedoom.
fetch gzdoom https://zdoom.org/files/gzdoom/bin/gzdoom-bin-2-1-1-x64.zip \
    e37d2caa79213dcba5cd671355f871fff9ae4cc993f88360d1fce0dd765fb740 zip
fetch freedoom "$gh/freedoom/freedoom/releases/download/v0.13.0/freedoom-0.13.0.zip" \
    3f9b264f3e3ce503b4fb7f6bdcb1f419d93c7b546f4df3e874dd878db9688f59 zip
test -f "$dir/gzdoom/freedoom1.wad" || cp "$dir/freedoom/freedoom-0.13.0/freedoom1.wad" "$dir/gzdoom/"
# Second batch (feat/app-blockers): Haskell, MinGW-w64/MSYS2, CMake-built
# MSVC, Go, Win32/MFC and Qt GUI programs.
fetch pandoc "$gh/jgm/pandoc/releases/download/3.6/pandoc-3.6-windows-x86_64.zip" \
    06732b7b96d3b99f711ba1bf24f289fcb5bc9561192bdc1bd9514c17c8aa2c20 zip
fetch mingit "$gh/git-for-windows/git/releases/download/v2.47.1.windows.1/MinGit-2.47.1-64-bit.zip" \
    50b04b55425b5c465d076cdb184f63a0cd0f86f6ec8bb4d5860114a713d2c29a zip
fetch ninja "$gh/ninja-build/ninja/releases/download/v1.12.1/ninja-win.zip" \
    f550fec705b6d6ff58f2db3c374c2277a37691678d6aba463adcbb129108467a zip
fetch cmake "$gh/Kitware/CMake/releases/download/v3.31.2/cmake-3.31.2-windows-x86_64.zip" \
    109c29a744d648863d3637b4963c90088045c8d92799c68c9b9d8713407776c8 zip
fetch gh "$gh/cli/cli/releases/download/v2.63.2/gh_2.63.2_windows_amd64.zip" \
    da7eaeb29cd9251cc477402681efc72ac2283ced94e63a69c1e3bc9aca99eb9b zip
fetch hugo "$gh/gohugoio/hugo/releases/download/v0.140.2/hugo_0.140.2_windows-amd64.zip" \
    14b13e4d7c8bce117a757b15133b4252dc5793542398d0566afebe4fb0b542aa zip
fetch graphviz https://gitlab.com/api/v4/projects/4207231/packages/generic/graphviz-releases/12.2.1/windows_10_cmake_Release_Graphviz-12.2.1-win64.zip \
    82c34e6a73b8158bee357d1c51aac08925edc8f4a9f517f591fb8df989405ad4 zip
fetch python313 https://www.python.org/ftp/python/3.13.1/python-3.13.1-embed-amd64.zip \
    7b7923ff0183a8b8fca90f6047184b419b108cb437f75fc1c002f9d2f8bcec16 zip
fetch notepad4 "$gh/zufuliu/notepad4/releases/download/v26.10r6392/Notepad4_en_x64_v26.10r6392.zip" \
    1be2dc06b18a517054541af74775e9623eef19f436a2fdb60cc1895bc6aa1067 zip
fetch mpchc "$gh/clsid2/mpc-hc/releases/download/2.3.7/MPC-HC.2.3.7.x64.zip" \
    c649068b0debc77a4c025dbb95f1646360e9a35a2649ebfc294858557ac8ea04 zip
fetch sqlitebrowser "$gh/sqlitebrowser/sqlitebrowser/releases/download/v3.13.1/DB.Browser.for.SQLite-v3.13.1-win64.zip" \
    22375e275ec42d96de1d3b8e9ea4ed86d2a3505c4d0ffcbd1af67aa4003e5e4d zip
fetch ditto "$gh/sabrogden/Ditto/releases/download/3.24.246.0/DittoPortable_64bit_3_24_246_0.zip" \
    d3e1e90d6cf8fa8fc067d718d150422f34feac40081137643b2987cd6da0f004 zip
# Qt 6 GUI programs (feat/gui-threads): each Qt event loop on a worker
# thread owns a message-only window, so these exercise USER32 threading.
fetch copyq "$gh/hluk/CopyQ/releases/download/v17.0.0/copyq-17.0.0.zip" \
    1601e47339d4eda19b6f4890a00cbbe7fd00a7e5d5c3b613b9b2c8d3eeb04d19 zip
fetch flameshot "$gh/flameshot-org/flameshot/releases/download/v15.0.0/flameshot-15.0.0-win64.zip" \
    c07506aafb5a4af6a31177b9e4d001f6d14abbb112dd43a21ff7e636f9958a95 zip
fetch qview "$gh/jurplel/qView/releases/download/7.1/qView-7.1-win64.zip" \
    dce9dc09be15c003d5bf4a73971b7e66790c66692db163813b9f266341bcaa25 zip
# Multimedia programs (feat/media-dlls).
fetch virtualdub https://downloads.sourceforge.net/project/virtualdub/virtualdub-win/1.10.4.35491/VirtualDub-1.10.4-AMD64.zip \
    9bf4df3de27b204c5dd4feaf7f72cd4d7e025d72bb46f39daf0587da4a824e5b zip
fetch mpg123 https://www.mpg123.de/download/win64/1.32.10/mpg123-1.32.10-x86-64.zip \
    3299edc2a29bb0b4a2015d1c2e2492c33575b21a66a021f58b9d2b79fdf6ba81 zip
fetch openmpt https://download.openmpt.org/archive/openmpt/1.31/OpenMPT-1.31.15.00-portable-amd64.zip \
    9014a70b6c03344184d1e837586a6bfb0bf83d0cb3a83b9a4e21fd6dd2ef8588 zip
# Text and imaging (feat/gdi-dwrite-crashes): Scintilla draws with GDI or
# with DirectWrite and Direct2D; JPEGView draws with GDI and GDI+.
fetch scite https://www.scintilla.org/wscite570.zip \
    2a3913b267d1b243715751fa25231bf0dc0cee023823d12311358e08349133f9 zip
fetch jpegview "$gh/sylikc/jpegview/releases/download/v1.3.46/JPEGView_1.3.46.zip" \
    ba71d5983b6c9e2dc55abbec0da53be54e67cf3251d6e9d2d8be82fe7d85bbe5 zip
# Players, encoders, recorders and emulators (feat/media-dlls, second round).
fetch ffmpeg https://www.gyan.dev/ffmpeg/builds/packages/ffmpeg-9.1-essentials_build.zip \
    b9bbbb3acece000cbeec994f856649354e52c773807841e78908374b24d658fd zip
fetch mpv "$gh/shinchiro/mpv-winbuild-cmake/releases/download/20261210/mpv-x86_64-20261210-git-afd386480c.7z" \
    f91b579ecbbf620c7dcd4de100e5a79589fb5ea224e9d2e95c78c792d5eea63a zip
fetch handbrake "$gh/HandBrake/HandBrake/releases/download/1.12.0/HandBrakeCLI-1.12.0-win-x86_64.zip" \
    1b2e6b7dbd78e434d681a5171f779358ea0b4b73392fc182804c146bd37af4b7 zip
fetch vlc https://get.videolan.org/vlc/3.0.24/win64/vlc-3.0.24-win64.zip \
    fcf30850371ad10c9373cc4f0f4501e7dee49e3e9ae9f20c72fb2661a1ca6323 zip
fetch scummvm https://downloads.scummvm.org/frs/scummvm/2026.4.0/scummvm-2026.4.0-win32-x86_64.zip \
    fb60cfc0828ed86ef24a60c04b9390676493ab85892d81c56d1de90367d56736 zip
# A freeware game from ScummVM's own download page.
fetch lure "https://downloads.scummvm.org/frs/extras/Lure%20of%20the%20Temptress/lure-1.1.zip" \
    f3178245a1483da1168c3a11e70b65d33c389f1f5df63d4f3a356886c1890108 zip
scumm="$dir/scummvm/scummvm-2026.4.0-win32-x86_64"
test -d "$scumm/lure" || cp -R "$dir/lure/lure" "$scumm/lure"
fetch dosboxx "$gh/joncampbell123/dosbox-x/releases/download/dosbox-x-v2026.12.01/dosbox-x-vsbuild-win64-2026.12.01-portable.zip" \
    631ec7d088e60695bedf567b02d586fc0d8217b6b144588a3992064200141ab6 zip
fetch obs "$gh/obsproject/obs-studio/releases/download/33.0.3/OBS-Studio-33.0.3-Windows-x64.zip" \
    18a68c325adbda6f6082d5281021a8d1e35a6432842800618e8690b71925c107 zip
# Games with music for the MIDI synthesizer.
fetch cdoom "$gh/chocolate-doom/chocolate-doom/releases/download/chocolate-doom-3.1.1/chocolate-doom-3.1.1-win64.zip" \
    58c34c61ae954493fce5ff01fd553898240a0de25658aa97b43ac9510c49581f zip
test -f "$dir/cdoom/freedoom1.wad" || cp "$dir/freedoom/freedoom-0.13.0/freedoom1.wad" "$dir/cdoom/"
fetch ottd https://cdn.openttd.org/openttd-releases/16.0/openttd-16.0-windows-win64.zip \
    db4a41bb5f5c4fa331a4fa0fd3a35222d3c61465351955c67001d701b435038a zip
fetch opengfx https://cdn.openttd.org/opengfx-releases/8.0/opengfx-8.0-all.zip \
    43a0c1dabf39cb865394f3a6cc36d4da5c10ecfaaf55652043104806810903be zip
fetch opensfx https://cdn.openttd.org/opensfx-releases/1.0.3/opensfx-1.0.3-all.zip \
    e0a218b7dd9438e701503b0f84c25a97c1c11b7c2f025323fb19d6db16ef3759 zip
fetch openmsx https://cdn.openttd.org/openmsx-releases/0.4.2/openmsx-0.4.2-all.zip \
    5a4277a2e62d87f2952ea5020dc20fb2f6ffafdccf9913fbf35ad45ee30ec762 zip
base="$dir/ottd/openttd-16.0-windows-win64/baseset"
test -f "$base/opengfx-8.0.tar" || cp "$dir/opengfx/opengfx-8.0.tar" "$dir/opensfx/opensfx-1.0.3.tar" "$base/"
# The game looks for music outside of archives only.
test -d "$base/openmsx-0.4.2" || tar xf "$dir/openmsx/openmsx-0.4.2.tar" -C "$base"
echo "survey programs ready in $dir"
