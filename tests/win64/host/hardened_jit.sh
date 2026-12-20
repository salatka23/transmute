#!/bin/sh
set -eu
# Sign a private copy. Leave the executable used by other tests untouched.
scratch=$(mktemp -d "$2/jit-sign.XXXXXX")
trap 'rm -rf "$scratch"' EXIT
cp "$1" "$scratch/probe"
codesign --force --sign - --options runtime --entitlements "$(dirname "$0")/jit.entitlements" "$scratch/probe"
codesign --verify --strict "$scratch/probe"
shift 2
"$scratch/probe" "$@"
