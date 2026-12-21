#!/bin/sh
# ICSharpCode SharpZipLib v1.3.3, MIT. Only the publisher's source files
# and license are retrieved. No precompiled assembly or installer is used.
set -eu
cd "$(dirname "$0")/../.."
dir=artifacts/win64/sharpzip-cs
release=1b1ab013ce1df02d8f27cf582197759c614d9126
base="https://raw.githubusercontent.com/icsharpcode/SharpZipLib/$release"
mkdir -p artifacts/win64
stage=$(mktemp -d artifacts/win64/sharpzip.XXXXXX)
trap 'rm -rf "$stage"' EXIT
cat >"$stage/manifest" <<'MANIFEST'
d7fbbc16f871bf24fa5624c7eaf945054b778985f32676dcacba41fddca61133  LICENSE.txt
2999e42fd53fd31705517752008cbba77a3129fae30d2e1d36aa07a91404c27a  samples/ICSharpCode.SharpZipLib.Samples/cs/Cmd_BZip2/Cmd_BZip2.cs
7d6f1457fee4d95cd5271a622f8d9226bf61f5834a26d7e1a68fdc5946e9bfd7  samples/ICSharpCode.SharpZipLib.Samples/cs/Cmd_BZip2/Properties/AssemblyInfo.cs
e7f4e9043c646a7ecbb1b99a7665540b8ade2e89f7a23ae925893e968604f30c  src/ICSharpCode.SharpZipLib/BZip2/BZip2.cs
ebd1e0a78f63289281be4e3f3a78b62fb23e73b76bd960165465f25108180a2b  src/ICSharpCode.SharpZipLib/BZip2/BZip2Constants.cs
8343ff7ca12131525bc5180d3304436d253518d62937613dd22e1ee1d69f799f  src/ICSharpCode.SharpZipLib/BZip2/BZip2Exception.cs
0928a144a7ab3a6e82032924c755f5ec81696bd9272a03d77d678f7cef9c5a43  src/ICSharpCode.SharpZipLib/BZip2/BZip2InputStream.cs
d3b16dd5fe53894b5f14bd049d38c581e3d49d9d5362a0cd4f6995b864921435  src/ICSharpCode.SharpZipLib/BZip2/BZip2OutputStream.cs
f443ae2a2c61c14fb822349101e2fd4dd022c964c1164e92d2acf36efff518e9  src/ICSharpCode.SharpZipLib/Checksum/BZip2Crc.cs
b2702630c60632fbfa9f60a565fec79abbac60beb5d619c903ceaabeb593e841  src/ICSharpCode.SharpZipLib/Checksum/CrcUtilities.cs
32b3d05de60dcf3764142885206200b258be847ca4fd488e32e6dfe068d9270b  src/ICSharpCode.SharpZipLib/Checksum/IChecksum.cs
1824f4fb34890a1cb4a8c292f78a910cf8199ab6aa3bdf850aed9292a119a38e  src/ICSharpCode.SharpZipLib/Core/Exceptions/SharpZipBaseException.cs
8f62c5cfd77d9ed6295f362ad950f71b94d501285fd83fa5b3a581d1403f6f46  src/ICSharpCode.SharpZipLib/Core/Exceptions/StreamDecodingException.cs
fc632022e5c44c7524a8cc900e77938373c161d15b094832c28c99edf1ac77fa  src/ICSharpCode.SharpZipLib/Core/Exceptions/StreamUnsupportedException.cs
fa3c4aa88f887ea66b2c2f47228b56f8440862913da9f5de17f424ff7d7d7b47  src/ICSharpCode.SharpZipLib/Core/Exceptions/UnexpectedEndOfStreamException.cs
ba3938db192c344ca9a383969ee856de254306c195fbd46ec4a2526b01964384  src/ICSharpCode.SharpZipLib/Core/Exceptions/ValueOutOfRangeException.cs
0c2ecf761cdb241b6ad776e0285bd7b5c009b63d96895af86d04c8068809f89e  src/ICSharpCode.SharpZipLib/Core/StreamUtils.cs
MANIFEST

if test -L "$dir"; then
    echo "Refusing a symlink as the source directory" >&2
    exit 1
fi
if test -d "$dir"; then
    (cd "$dir" && shasum -a 256 -c -) <"$stage/manifest"
    exit
fi
if test -e "$dir"; then
    echo "Target exists and is not a directory" >&2
    exit 1
fi

mkdir "$stage/files"
while read -r sha name; do
    mkdir -p "$stage/files/$(dirname "$name")"
    curl -fsSL --retry 3 --max-time 60 --proto '=https' --proto-redir '=https' \
        "$base/$name" -o "$stage/files/$name"
    (cd "$stage/files" && echo "$sha  $name" | shasum -a 256 -c -)
done <"$stage/manifest"
mv "$stage/files" "$dir"
