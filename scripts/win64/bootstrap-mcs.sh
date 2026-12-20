#!/bin/sh
# Optional independent compiler and oracle for owned C# tests only. Never
# loaded by transmute-win64. Digest from the published arm64_sequoia entry
# at https://formulae.brew.sh/api/formula/mono.json (Mono 6.14.1).
set -eu
cd "$(dirname "$0")/../.."
test "$(uname -sm)" = 'Darwin arm64' || { echo 'Use a native Apple Silicon shell' >&2; exit 1; }
root="$PWD/artifacts/tools/mcs"
mkdir -p artifacts/tools
stage=$(mktemp -d "$PWD/artifacts/tools/mcs-install.XXXXXX")
trap 'rm -rf "$stage"' EXIT
export HOME="$stage" CFFIXED_USER_HOME="$stage" TMPDIR="$stage"
verify_mcs() {
    MONO_PATH="$1/lib/mono/4.5" MONO_GAC_PREFIX="$1" MONO_CFG_DIR="$1/etc" \
        "$1/bin/mono-sgen" "$1/lib/mono/4.5/mcs.exe" --version
}
if test -x "$root/bin/mono-sgen" && test -f "$root/lib/mono/4.5/mcs.exe"; then
    verify_mcs "$root"
    exit 0
fi
test ! -e "$root" || { echo "Existing incomplete installation at $root" >&2; exit 1; }

sha=8a45ead0f2fb2e11f539178f69c96f2a6957c06823125d400bdd7faa04dfc27f
# No account required. The registry issues an anonymous pull token.
token=$(curl -q -fsSL --retry 3 'https://ghcr.io/token?service=ghcr.io&scope=repository:homebrew/core/mono:pull' |
    python3 -c 'import json,sys; print(json.load(sys.stdin)["token"])')
curl -q -fsSL --retry 3 -H "Authorization: Bearer $token" \
    "https://ghcr.io/v2/homebrew/core/mono/blobs/sha256:$sha" -o "$stage/mono.tgz"
echo "$sha  $stage/mono.tgz" | shasum -a 256 -c -
# Use Mono's open-source BCL and compiler only in this private tree. Leave
# developer frameworks, reference packs, AOT caches and other tools out.
tar -tzf "$stage/mono.tgz" | grep -E \
    '^mono/6\.14\.1/(LICENSE|bin/mono-sgen|lib/(libmono-native(\.0)?\.dylib|libMonoPosixHelper.dylib|mono/(4\.5/(mcs\.exe|mscorlib\.dll)|(4\.5/|gac/[^/]+/[^/]+/)(System|System.Core|Mono.Security|System.Xml|System.Numerics|System.Configuration)\.dll))|etc/mono/(config|4\.5/machine.config))$' > "$stage/selected"
tar -xzf "$stage/mono.tgz" -C "$stage" -T "$stage/selected"
verify_mcs "$stage/mono/6.14.1"
mv "$stage/mono/6.14.1" "$root"
