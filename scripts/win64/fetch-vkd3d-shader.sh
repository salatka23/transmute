#!/bin/sh
# Optional native macOS arm64 libvkd3d-shader.dylib for Win64 HLSL -> DXBC
# compilation (loaded at runtime via TRANSMUTE_VKD3D_SHADER or
# artifacts/tools/vkd3d-shader/current/libvkd3d-shader.dylib).
#
# Built strictly from checksum-pinned authentic upstream sources with zero
# root privileges, zero system modifications, and zero Homebrew packages
# (requires only macOS 15 + Xcode Command Line Tools):
#   - WineHQ vkd3d 2.2 (LGPL-2.1-or-later)
#   - KhronosGroup SPIRV-Headers vulkan-sdk-1.4.357.0 (MIT / Khronos)
#   - GNU Bison 3.8.2 (GPL-3.0-or-later with Bison parser exception;
#     build-time parser generator only, never linked into the dylib)
#
# Source lists, ABI version numbers, and exported symbols are derived directly
# from upstream vkd3d's Makefile.am and libs/vkd3d-shader/vkd3d_shader.map.
# Top-level ./configure && make is not run directly because vkd3d's configure
# unconditionally requires libvkd3d-only dependencies (Vulkan-Headers,
# pkg-config, Perl JSON for regenerating the already-bundled spirv_grammar.h)
# and Makefile.in uses GNU Make 4.3+ grouped targets (&:) unsupported by macOS
# /usr/bin/make (GNU Make 3.81).
#
# Nothing from vkd3d is committed or redistributed; outputs stay under the
# git-ignored artifacts/tools/vkd3d-shader directory (or --output-dir).
#
# Usage:
#   scripts/win64/fetch-vkd3d-shader.sh [options]
#
# Options:
#   --print-path       Print only the absolute libvkd3d-shader.dylib path to
#                      stdout (progress messages go to stderr).
#   --verify-only      Verify an existing built dylib and run the HLSL -> DXBC
#                      smoke check without downloading or rebuilding.
#   --force            Rebuild even if a matching verified build exists.
#   --output-dir DIR   Override output root (default: artifacts/tools/vkd3d-shader).
#   -h, --help         Show this help text.
#
# Environment variables:
#   VKD3D_SHADER_DIR        Same as --output-dir (CLI flag takes precedence).
#   VKD3D_SHADER_CACHE_DIR  Optional directory to cache/reuse SHA-256-verified
#                           upstream downloads across runs.
#   VKD3D_SHADER_BISON      Optional path to an existing GNU Bison >= 3.0 binary.
#   VKD3D_SHADER_JOBS       Parallel compile job count (default: hw.ncpu).
#   VKD3D_SHADER_CC         C compiler override (default: cc).
#   VKD3D_SHADER_FLEX       Flex override (default: flex).
set -eu

vkd3d_version=2.2
vkd3d_url="https://dl.winehq.org/vkd3d/source/vkd3d-$vkd3d_version.tar.xz"
vkd3d_sha256=6f8cdbfc52e36eb74ab6aff42b1e958c3d9af912ab8f23d16d63711f2bab051b

spirv_headers_tag=vulkan-sdk-1.4.357.0
spirv_headers_commit=29981f65241605e08b0ede4cfeb999fe3b723c6a
spirv_headers_base="https://raw.githubusercontent.com/KhronosGroup/SPIRV-Headers/$spirv_headers_commit"
spirv_h_sha256=a34dcfaad598f5ffdd0127300e2a2a9ab7f58f0a598a9e8ba4ac9d751d851234
glsl_std_450_h_sha256=d18a932ee97c268a57e33134651d554dbe71a5654b975e89e9e9487fa59ac9df
spirv_license_sha256=ea43b1de38a6f90c488800d66dec1ed671e68cda530266bc96951fb5b6307613

bison_version=3.8.2
bison_sha256=9bba0214ccf7f1079c5d59210045227bcf619519840ebfa80cd3849cff5a5bf2

build_stamp="vkd3d=$vkd3d_version spirv=$spirv_headers_tag@$spirv_headers_commit bison=$bison_version arch=arm64 abi=1"

orig_pwd=$PWD
cd "$(dirname "$0")/../.."
repo=$PWD

print_path=0
verify_only=0
force_rebuild=0
out_root=${VKD3D_SHADER_DIR:-}

usage() {
    cat <<'EOF'
Usage: scripts/win64/fetch-vkd3d-shader.sh [options]

Build and smoke-verify a native macOS arm64 libvkd3d-shader.dylib from
checksum-pinned upstream vkd3d 2.2 + SPIRV-Headers sources.

Options:
  --print-path       Print only the absolute libvkd3d-shader.dylib path on stdout
  --verify-only      Verify an existing build without downloading or rebuilding
  --force            Rebuild even if a verified build already exists
  --output-dir DIR   Override output root (default: artifacts/tools/vkd3d-shader)
  -h, --help         Show this help text

Environment:
  VKD3D_SHADER_DIR        Output root override
  VKD3D_SHADER_CACHE_DIR  Optional verified download cache directory
  VKD3D_SHADER_BISON      Optional GNU Bison >= 3.0 executable
  VKD3D_SHADER_JOBS       Parallel make job count (default: sysctl -n hw.ncpu)
  VKD3D_SHADER_CC         C compiler override (default: cc)
  VKD3D_SHADER_FLEX       Flex override (default: flex)
EOF
}

die() {
    printf 'fetch-vkd3d-shader.sh: error: %s\n' "$*" >&2
    exit 1
}

log() {
    if test "$print_path" -eq 1; then
        printf 'fetch-vkd3d-shader.sh: %s\n' "$*" >&2
    else
        printf 'fetch-vkd3d-shader.sh: %s\n' "$*"
    fi
}

while test $# -gt 0; do
    case "$1" in
        --print-path) print_path=1 ;;
        --verify-only) verify_only=1 ;;
        --force) force_rebuild=1 ;;
        --output-dir)
            shift
            test $# -gt 0 || { usage >&2; exit 2; }
            out_root=$1
            ;;
        --output-dir=*)
            out_root=${1#--output-dir=}
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            printf 'fetch-vkd3d-shader.sh: unknown option: %s\n' "$1" >&2
            usage >&2
            exit 2
            ;;
    esac
    shift
done

if test "$verify_only" -eq 1 && test "$force_rebuild" -eq 1; then
    die "--verify-only and --force cannot be combined"
fi

resolve_path() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *) printf '%s/%s\n' "$orig_pwd" "$1" ;;
    esac
}

if test -n "$out_root"; then
    dir=$(resolve_path "$out_root")
else
    dir="$repo/artifacts/tools/vkd3d-shader"
fi

cache_dir=
if test -n "${VKD3D_SHADER_CACHE_DIR:-}"; then
    cache_dir=$(resolve_path "$VKD3D_SHADER_CACHE_DIR")
fi

cc=${VKD3D_SHADER_CC:-cc}
flex=${VKD3D_SHADER_FLEX:-flex}
custom_bison=${VKD3D_SHADER_BISON:-}

# Strict Apple Silicon host check (matches bootstrap-llvm.sh / fetch-winetest.sh).
host_sm=$(uname -sm)
test "$host_sm" = 'Darwin arm64' ||
    die "requires a native Apple Silicon (Darwin arm64) shell; found '$host_sm'"

if test -n "${VKD3D_SHADER_JOBS:-}"; then
    jobs=$VKD3D_SHADER_JOBS
else
    jobs=$(sysctl -n hw.ncpu 2>/dev/null || echo 1)
fi
case "$jobs" in
    ''|*[!0-9]*|0) die "VKD3D_SHADER_JOBS must be a positive integer, got '$jobs'" ;;
esac

# Check required stock macOS / Xcode Command Line Tools binaries up front.
for tool in "$cc" shasum mktemp awk sed nm otool lipo codesign; do
    command -v "$tool" >/dev/null 2>&1 ||
        die "required tool '$tool' not found (install Xcode Command Line Tools: xcode-select --install)"
done
if test "$verify_only" -eq 0; then
    for tool in curl tar make m4 "$flex"; do
        command -v "$tool" >/dev/null 2>&1 ||
            die "required build tool '$tool' not found (install Xcode Command Line Tools: xcode-select --install)"
    done
fi

stage=
cleanup() {
    if test -n "$stage" && test -d "$stage"; then
        rm -rf "$stage"
    fi
}
trap cleanup EXIT
trap 'cleanup; exit 130' INT
trap 'cleanup; exit 143' TERM

if test "$verify_only" -eq 1; then
    stage=$(mktemp -d "${TMPDIR:-/tmp}/vkd3d-shader-verify.XXXXXX")
else
    mkdir -p "$dir"
    stage=$(mktemp -d "$dir/stage.XXXXXX")
fi

# Verify that cc actually invokes a working compiler (not an uninstalled Xcode shim).
printf 'int main(void) { return 0; }\n' >"$stage/cc_sanity.c"
"$cc" -arch arm64 -std=c99 "$stage/cc_sanity.c" -o "$stage/cc_sanity" >/dev/null 2>&1 ||
    die "C compiler '$cc' failed sanity compile for arm64 (accept Xcode CLT license or run xcode-select --install)"
rm -f "$stage/cc_sanity.c" "$stage/cc_sanity"

sha256_file() {
    shasum -a 256 "$1" | awk '{ print $1 }'
}

sha256_verify() { # expected_sha file
    printf '%s  %s\n' "$1" "$2" | shasum -a 256 -c - >/dev/null 2>&1
}

fetch_pinned() { # expected_sha filename url [mirror_url ...]
    _sha=$1
    _file=$2
    shift 2
    _dest="$dl_dir/$_file"

    if test -f "$_dest"; then
        if sha256_verify "$_sha" "$_dest"; then
            return 0
        fi
        _got=$(sha256_file "$_dest")
        die "SHA-256 mismatch for cached $_dest (expected $_sha, got $_got)"
    fi

    _part=$(mktemp "$dl_dir/$_file.part.XXXXXX")
    _ok=0
    for _url in "$@"; do
        log "downloading $_file from $_url"
        if curl -fsSL --retry 3 --connect-timeout 20 --proto '=https' --proto-redir '=https' "$_url" -o "$_part"; then
            if sha256_verify "$_sha" "$_part"; then
                mv "$_part" "$_dest"
                _ok=1
                break
            fi
            _got=$(sha256_file "$_part")
            printf 'fetch-vkd3d-shader.sh: SHA-256 mismatch from %s (expected %s, got %s)\n' \
                "$_url" "$_sha" "$_got" >&2
            rm -f "$_part"
        else
            printf 'fetch-vkd3d-shader.sh: download failed from %s\n' "$_url" >&2
            rm -f "$_part"
        fi
    done

    if test "$_ok" -ne 1; then
        rm -f "$_part"
        die "failed to fetch and verify $_file (expected SHA-256 $_sha)"
    fi
    sha256_verify "$_sha" "$_dest" || die "post-move SHA-256 verification failed for $_dest"
}

check_bison_version() { # bison_path
    _bver=$("$1" --version 2>/dev/null | awk 'NR == 1 { print $NF }')
    _bmaj=$(printf '%s\n' "$_bver" | awk -F. '{ print $1 }')
    case "$_bmaj" in
        ''|*[!0-9]*) return 1 ;;
    esac
    test "$_bmaj" -ge 3
}

# Parse a Makefile.am variable assignment (handling backslash continuations)
# and emit one whitespace-separated token per line.
extract_am_var() { # makefile_am var_name
    awk -v var="$2" '
        function emit(s,   n, i, a) {
            n = split(s, a, /[ \t]+/)
            for (i = 1; i <= n; i++) {
                if (a[i] != "") print a[i]
            }
        }
        in_var {
            line = $0
            cont = (line ~ /\\[ \t]*$/)
            sub(/\\[ \t]*$/, "", line)
            emit(line)
            if (!cont) in_var = 0
            next
        }
        $0 ~ ("^[ \t]*" var "[ \t]*=") {
            line = $0
            sub("^[ \t]*" var "[ \t]*=", "", line)
            cont = (line ~ /\\[ \t]*$/)
            sub(/\\[ \t]*$/, "", line)
            emit(line)
            if (cont) in_var = 1
        }
    ' "$1"
}

# Parse exported global C symbol names from upstream vkd3d_shader.map.
extract_map_symbols() { # map_file
    awk '
        /^[ \t]*global:[ \t]*$/ { in_global = 1; next }
        /^[ \t]*local:[ \t]*$/ { in_global = 0; next }
        in_global && /^[ \t]*[A-Za-z_][A-Za-z0-9_]*;[ \t]*$/ {
            sym = $0
            gsub(/[ \t;]/, "", sym)
            print sym
        }
    ' "$1" | LC_ALL=C sort -u
}

# Write and run the dynamic-loading HLSL -> DXBC smoke verifier.
# Exercises exported vkd3d_shader_compile() and vkd3d_shader_parse_dxbc(..., 0, ...)
# (normal checksum verification, zero custom crypto), plus checksum/payload tamper
# rejection and invalid-HLSL error reporting.
run_smoke_check() { # installed_dir
    _vdir=$1
    _vdylib="$_vdir/libvkd3d-shader.dylib"
    _vstage=$(mktemp -d "$stage/smoke.XXXXXX")

    cat >"$_vstage/smoke.c" <<'EOF'
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VKD3D_SHADER_NO_PROTOTYPES
#include "vkd3d_shader.h"

static uint32_t make_tag(unsigned char a, unsigned char b, unsigned char c, unsigned char d)
{
    return (uint32_t)a | ((uint32_t)b << 8) | ((uint32_t)c << 16) | ((uint32_t)d << 24);
}

static void *load_sym(void *lib, const char *name)
{
    void *sym;
    const char *err;

    dlerror();
    sym = dlsym(lib, name);
    err = dlerror();
    if (err || !sym)
    {
        fprintf(stderr, "smoke: dlsym(%s) failed: %s\n", name, err ? err : "NULL symbol");
        return NULL;
    }
    return sym;
}

struct api
{
    PFN_vkd3d_shader_get_version get_version;
    PFN_vkd3d_shader_get_supported_source_types get_source_types;
    PFN_vkd3d_shader_get_supported_target_types get_target_types;
    PFN_vkd3d_shader_compile compile;
    PFN_vkd3d_shader_free_shader_code free_shader_code;
    PFN_vkd3d_shader_free_messages free_messages;
    PFN_vkd3d_shader_parse_dxbc parse_dxbc;
    PFN_vkd3d_shader_free_dxbc free_dxbc;
};

static bool load_api(void *lib, struct api *api)
{
    void *s;

#define LOAD_FN(field, name) \
    do { \
        s = load_sym(lib, name); \
        if (!s) return false; \
        memcpy(&api->field, &s, sizeof(api->field)); \
    } while (0)

    LOAD_FN(get_version, "vkd3d_shader_get_version");
    LOAD_FN(get_source_types, "vkd3d_shader_get_supported_source_types");
    LOAD_FN(get_target_types, "vkd3d_shader_get_supported_target_types");
    LOAD_FN(compile, "vkd3d_shader_compile");
    LOAD_FN(free_shader_code, "vkd3d_shader_free_shader_code");
    LOAD_FN(free_messages, "vkd3d_shader_free_messages");
    LOAD_FN(parse_dxbc, "vkd3d_shader_parse_dxbc");
    LOAD_FN(free_dxbc, "vkd3d_shader_free_dxbc");

#undef LOAD_FN
    return true;
}

static bool verify_compile_and_dxbc(const struct api *api, const char *label,
        const char *hlsl, const char *entry, const char *profile,
        const struct vkd3d_shader_macro *macros, size_t macro_count)
{
    const struct vkd3d_shader_compile_option options[4] = {
        {VKD3D_SHADER_COMPILE_OPTION_API_VERSION, VKD3D_SHADER_API_VERSION_2_2},
        {VKD3D_SHADER_COMPILE_OPTION_STRIP_DEBUG, 1},
        {VKD3D_SHADER_COMPILE_OPTION_IEEE_754_FP, 0},
        {VKD3D_SHADER_COMPILE_OPTION_BACKWARD_COMPATIBILITY,
         VKD3D_SHADER_COMPILE_OPTION_CONST_GLOBAL_UNIFORMS},
    };
    struct vkd3d_shader_hlsl_source_info hlsl_info = {0};
    struct vkd3d_shader_preprocess_info preproc_info = {0};
    struct vkd3d_shader_compile_info compile_info = {0};
    struct vkd3d_shader_code code = {0};
    struct vkd3d_shader_dxbc_desc desc = {0};
    struct vkd3d_shader_dxbc_desc bad_desc = {0};
    struct vkd3d_shader_code tampered = {0};
    char *compile_msgs = NULL;
    char *parse_msgs = NULL;
    char *bad_msgs = NULL;
    unsigned char *copy = NULL;
    uint32_t hdr_checksum[4];
    bool has_isgn = false, has_osgn = false, has_shader = false;
    bool ok = false;
    size_t i;
    int ret;

    hlsl_info.type = VKD3D_SHADER_STRUCTURE_TYPE_HLSL_SOURCE_INFO;
    hlsl_info.profile = profile;
    hlsl_info.entry_point = entry;

    preproc_info.type = VKD3D_SHADER_STRUCTURE_TYPE_PREPROCESS_INFO;
    preproc_info.next = &hlsl_info;
    preproc_info.macros = macros;
    preproc_info.macro_count = macro_count;

    compile_info.type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO;
    compile_info.next = &preproc_info;
    compile_info.source.code = hlsl;
    compile_info.source.size = strlen(hlsl);
    compile_info.source_type = VKD3D_SHADER_SOURCE_HLSL;
    compile_info.target_type = VKD3D_SHADER_TARGET_DXBC_TPF;
    compile_info.options = options;
    compile_info.option_count = 4;
    compile_info.log_level = VKD3D_SHADER_LOG_INFO;

    ret = api->compile(&compile_info, &code, &compile_msgs);
    if (ret != VKD3D_OK)
    {
        fprintf(stderr, "smoke: [%s] vkd3d_shader_compile failed (%d): %s\n",
                label, ret, compile_msgs ? compile_msgs : "(no messages)");
        goto done;
    }
    if (!code.code || code.size < 32)
    {
        fprintf(stderr, "smoke: [%s] DXBC output too small (%zu bytes)\n", label, code.size);
        goto done;
    }
    if (memcmp(code.code, "DXBC", 4) != 0)
    {
        fprintf(stderr, "smoke: [%s] missing DXBC container magic\n", label);
        goto done;
    }

    /* Normal DXBC parse with flags == 0 validates the container checksum via vkd3d-shader itself. */
    ret = api->parse_dxbc(&code, 0, &desc, &parse_msgs);
    if (ret != VKD3D_OK)
    {
        fprintf(stderr, "smoke: [%s] vkd3d_shader_parse_dxbc(flags=0) failed (%d): %s\n",
                label, ret, parse_msgs ? parse_msgs : "(no messages)");
        goto done;
    }
    if (desc.tag != make_tag('D', 'X', 'B', 'C') || desc.version != 1 || desc.size != code.size)
    {
        fprintf(stderr, "smoke: [%s] unexpected DXBC header (tag=0x%08x ver=%u size=%zu vs %zu)\n",
                label, desc.tag, desc.version, desc.size, code.size);
        goto done;
    }
    if ((desc.checksum[0] | desc.checksum[1] | desc.checksum[2] | desc.checksum[3]) == 0)
    {
        fprintf(stderr, "smoke: [%s] DXBC container checksum is all zeros\n", label);
        goto done;
    }
    memcpy(hdr_checksum, (const unsigned char *)code.code + 4, sizeof(hdr_checksum));
    if (memcmp(hdr_checksum, desc.checksum, sizeof(hdr_checksum)) != 0)
    {
        fprintf(stderr, "smoke: [%s] parsed DXBC checksum does not match header bytes\n", label);
        goto done;
    }

    for (i = 0; i < desc.section_count; ++i)
    {
        uint32_t tag = desc.sections[i].tag;
        if (tag == make_tag('I', 'S', 'G', 'N'))
            has_isgn = true;
        else if (tag == make_tag('O', 'S', 'G', 'N'))
            has_osgn = true;
        else if ((tag == make_tag('S', 'H', 'D', 'R') || tag == make_tag('S', 'H', 'E', 'X'))
                && desc.sections[i].data.size > 0)
            has_shader = true;
    }
    if (!has_isgn || !has_osgn || !has_shader)
    {
        fprintf(stderr, "smoke: [%s] missing expected DXBC sections (isgn=%d osgn=%d shdr=%d)\n",
                label, (int)has_isgn, (int)has_osgn, (int)has_shader);
        goto done;
    }

    /* Negative checksum check 1: corrupt a checksum byte; normal parse must reject it. */
    copy = malloc(code.size);
    if (!copy)
    {
        fprintf(stderr, "smoke: [%s] out of memory\n", label);
        goto done;
    }
    memcpy(copy, code.code, code.size);
    copy[4] ^= 0x01;
    tampered.code = copy;
    tampered.size = code.size;
    ret = api->parse_dxbc(&tampered, 0, &bad_desc, &bad_msgs);
    if (ret == VKD3D_OK)
    {
        api->free_dxbc(&bad_desc);
        fprintf(stderr, "smoke: [%s] parse_dxbc unexpectedly accepted corrupted checksum\n", label);
        goto done;
    }
    if (bad_msgs)
    {
        api->free_messages(bad_msgs);
        bad_msgs = NULL;
    }

    /* Negative checksum check 2: corrupt a payload byte; normal parse must reject it. */
    copy[4] ^= 0x01;
    copy[code.size - 1] ^= 0x01;
    memset(&bad_desc, 0, sizeof(bad_desc));
    ret = api->parse_dxbc(&tampered, 0, &bad_desc, &bad_msgs);
    if (ret == VKD3D_OK)
    {
        api->free_dxbc(&bad_desc);
        fprintf(stderr, "smoke: [%s] parse_dxbc unexpectedly accepted corrupted payload\n", label);
        goto done;
    }

    fprintf(stderr, "smoke: [%s] OK (%zu bytes, %zu chunks, checksum=%08x%08x%08x%08x)\n",
            label, code.size, desc.section_count,
            desc.checksum[0], desc.checksum[1], desc.checksum[2], desc.checksum[3]);
    ok = true;

done:
    free(copy);
    if (desc.sections)
        api->free_dxbc(&desc);
    if (code.code)
        api->free_shader_code(&code);
    if (compile_msgs)
        api->free_messages(compile_msgs);
    if (parse_msgs)
        api->free_messages(parse_msgs);
    if (bad_msgs)
        api->free_messages(bad_msgs);
    return ok;
}

int main(int argc, char **argv)
{
    static const char k_vs[] =
        "cbuffer vertexBuffer : register(b0)\n"
        "{\n"
        "  float4x4 ProjectionMatrix;\n"
        "};\n"
        "struct VS_INPUT\n"
        "{\n"
        "  float2 pos : POSITION;\n"
        "  float4 col : COLOR0;\n"
        "  float2 uv  : TEXCOORD0;\n"
        "};\n"
        "struct PS_INPUT\n"
        "{\n"
        "  float4 pos : SV_POSITION;\n"
        "  float4 col : COLOR0;\n"
        "  float2 uv  : TEXCOORD0;\n"
        "};\n"
        "PS_INPUT main(VS_INPUT input)\n"
        "{\n"
        "  PS_INPUT output;\n"
        "  output.pos = mul(ProjectionMatrix, float4(input.pos.xy, 0.0f, 1.0f));\n"
        "  output.col = input.col;\n"
        "  output.uv  = input.uv;\n"
        "  return output;\n"
        "}\n";

    static const char k_ps[] =
        "struct PS_INPUT\n"
        "{\n"
        "  float4 pos : SV_POSITION;\n"
        "  float4 col : COLOR0;\n"
        "  float2 uv  : TEXCOORD0;\n"
        "};\n"
        "sampler sampler0;\n"
        "Texture2D texture0;\n"
        "float4 main(PS_INPUT input) : SV_Target\n"
        "{\n"
        "  return input.col * texture0.Sample(sampler0, input.uv) * TINT_SCALE;\n"
        "}\n";

    static const char k_bad_hlsl[] =
        "float4 main() : SV_Target { return undefined_symbol; }\n";

    const struct vkd3d_shader_macro ps_macro = {"TINT_SCALE", "0.5f"};
    const struct vkd3d_shader_compile_option bad_options[1] = {
        {VKD3D_SHADER_COMPILE_OPTION_API_VERSION, VKD3D_SHADER_API_VERSION_2_2},
    };
    struct vkd3d_shader_hlsl_source_info bad_hlsl_info = {0};
    struct vkd3d_shader_preprocess_info bad_preproc_info = {0};
    struct vkd3d_shader_compile_info bad_info = {0};
    struct vkd3d_shader_code bad_code = {0};
    char *bad_msgs = NULL;
    struct api api = {0};
    void *lib;
    unsigned int major = 0, minor = 0, count = 0, i;
    const char *ver;
    const enum vkd3d_shader_source_type *src_types;
    const enum vkd3d_shader_target_type *tgt_types;
    bool has_hlsl = false, has_dxbc = false;
    int ret, exit_code = 1;

    if (argc != 2)
    {
        fprintf(stderr, "usage: %s <path-to-libvkd3d-shader.dylib>\n", argv[0]);
        return 2;
    }

    lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib)
    {
        fprintf(stderr, "smoke: dlopen(%s) failed: %s\n", argv[1], dlerror());
        return 1;
    }

    if (!load_api(lib, &api))
        goto out;

    ver = api.get_version(&major, &minor);
    if (!ver || major != 2 || minor != 2 || strncmp(ver, "vkd3d-shader 2.2", 16) != 0)
    {
        fprintf(stderr, "smoke: unexpected version '%s' (%u.%u)\n",
                ver ? ver : "(null)", major, minor);
        goto out;
    }
    fprintf(stderr, "smoke: loaded %s\n", ver);

    src_types = api.get_source_types(&count);
    for (i = 0; i < count; ++i)
    {
        if (src_types[i] == VKD3D_SHADER_SOURCE_HLSL)
            has_hlsl = true;
    }
    tgt_types = api.get_target_types(VKD3D_SHADER_SOURCE_HLSL, &count);
    for (i = 0; i < count; ++i)
    {
        if (tgt_types[i] == VKD3D_SHADER_TARGET_DXBC_TPF)
            has_dxbc = true;
    }
    if (!has_hlsl || !has_dxbc)
    {
        fprintf(stderr, "smoke: HLSL -> DXBC_TPF not reported as supported (hlsl=%d dxbc=%d)\n",
                (int)has_hlsl, (int)has_dxbc);
        goto out;
    }

    if (!verify_compile_and_dxbc(&api, "vs_4_0", k_vs, "main", "vs_4_0", NULL, 0))
        goto out;
    if (!verify_compile_and_dxbc(&api, "ps_4_0", k_ps, "main", "ps_4_0", &ps_macro, 1))
        goto out;

    /* Negative HLSL compilation test: must fail with non-empty diagnostics. */
    bad_hlsl_info.type = VKD3D_SHADER_STRUCTURE_TYPE_HLSL_SOURCE_INFO;
    bad_hlsl_info.profile = "ps_4_0";
    bad_hlsl_info.entry_point = "main";
    bad_preproc_info.type = VKD3D_SHADER_STRUCTURE_TYPE_PREPROCESS_INFO;
    bad_preproc_info.next = &bad_hlsl_info;
    bad_info.type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO;
    bad_info.next = &bad_preproc_info;
    bad_info.source.code = k_bad_hlsl;
    bad_info.source.size = strlen(k_bad_hlsl);
    bad_info.source_type = VKD3D_SHADER_SOURCE_HLSL;
    bad_info.target_type = VKD3D_SHADER_TARGET_DXBC_TPF;
    bad_info.options = bad_options;
    bad_info.option_count = 1;
    bad_info.log_level = VKD3D_SHADER_LOG_ERROR;

    ret = api.compile(&bad_info, &bad_code, &bad_msgs);
    if (ret == VKD3D_OK)
    {
        api.free_shader_code(&bad_code);
        fprintf(stderr, "smoke: invalid HLSL unexpectedly compiled\n");
        goto out;
    }
    if (!bad_msgs || bad_msgs[0] == '\0')
    {
        fprintf(stderr, "smoke: invalid HLSL failed without diagnostics\n");
        goto out;
    }
    api.free_messages(bad_msgs);
    bad_msgs = NULL;

    exit_code = 0;

out:
    if (bad_msgs)
        api.free_messages(bad_msgs);
    dlclose(lib);
    return exit_code;
}
EOF

    "$cc" -arch arm64 -std=c99 -Wall -Wextra -Wpedantic -Werror \
        -I"$_vdir/include" "$_vstage/smoke.c" -o "$_vstage/smoke" ||
        die "failed to compile HLSL -> DXBC smoke verifier"
    "$_vstage/smoke" "$_vdylib" ||
        die "HLSL -> DXBC smoke verification failed for $_vdylib"
    rm -rf "$_vstage"
}

verify_installed_dir() { # dir_to_verify
    _vdir=$1
    _vdylib="$_vdir/libvkd3d-shader.dylib"

    for _req in \
        libvkd3d-shader.dylib \
        include/vkd3d_shader.h \
        include/vkd3d_types.h \
        licenses/vkd3d-LICENSE \
        licenses/vkd3d-COPYING \
        licenses/vkd3d-AUTHORS \
        licenses/SPIRV-Headers-LICENSE \
        EXPORTS.txt \
        MANIFEST.txt \
        SHA256SUMS; do
        test -s "$_vdir/$_req" || die "missing or empty artifact file: $_vdir/$_req"
    done

    (cd "$_vdir" && shasum -a 256 -c SHA256SUMS >/dev/null) ||
        die "SHA256SUMS verification failed in $_vdir (re-run with --force to rebuild)"

    _archs=$(lipo -archs "$_vdylib")
    test "$_archs" = "arm64" ||
        die "expected single-slice arm64 dylib, got '$_archs' for $_vdylib"

    _id=$(otool -D "$_vdylib" | awk 'NR == 2 { gsub(/^[ \t]+|[ \t]+$/, ""); print }')
    test "$_id" = "@rpath/libvkd3d-shader.dylib" ||
        die "unexpected install_name '$_id' for $_vdylib"

    _otool_out=$(otool -L "$_vdylib")
    if ! printf '%s\n' "$_otool_out" | awk '
        NR == 2 { if ($1 != "@rpath/libvkd3d-shader.dylib") bad = 1; next }
        NR > 2 { deps++; if ($1 !~ /^\/usr\/lib\//) bad = 1 }
        END { exit (bad || deps < 1) ? 1 : 0 }
    '; then
        printf '%s\n' "$_otool_out" >&2
        die "unexpected non-system shared library dependencies in $_vdylib"
    fi

    _actual_exports=$(mktemp "$stage/actual-exports.XXXXXX")
    nm -gU "$_vdylib" | awk 'NF >= 3 && $2 ~ /^[A-Z]$/ { s = $3; sub(/^_/, "", s); print s }' |
        LC_ALL=C sort -u >"$_actual_exports"
    if ! cmp -s "$_actual_exports" "$_vdir/EXPORTS.txt"; then
        printf 'fetch-vkd3d-shader.sh: exported symbols differ from upstream vkd3d_shader.map\n' >&2
        diff -u "$_vdir/EXPORTS.txt" "$_actual_exports" >&2 || true
        rm -f "$_actual_exports"
        die "exported symbol verification failed for $_vdylib"
    fi
    rm -f "$_actual_exports"

    codesign --verify --strict "$_vdylib" >/dev/null 2>&1 ||
        die "codesign verification failed for $_vdylib"

    run_smoke_check "$_vdir"
}

emit_result() {
    _final_dylib="$dir/current/libvkd3d-shader.dylib"
    test -f "$_final_dylib" || die "expected output missing: $_final_dylib"
    if test "$print_path" -eq 1; then
        printf '%s\n' "$_final_dylib"
    else
        printf 'vkd3d-shader %s: %s\n' "$vkd3d_version" "$_final_dylib"
    fi
}

out="$dir/$vkd3d_version"

# Verify-only mode: validate existing installation without touching network or sources.
if test "$verify_only" -eq 1; then
    test -d "$out" || die "no built installation found at $out"
    test -f "$out/.complete" || die "incomplete installation at $out (missing .complete)"
    verify_installed_dir "$out"
    emit_result
    exit 0
fi

# Fast idempotent path: reuse verified matching build unless --force was requested.
if test "$force_rebuild" -eq 0 && test -f "$out/.complete" &&
   test "$(cat "$out/.complete")" = "$build_stamp"; then
    log "reusing existing vkd3d-shader $vkd3d_version at $out"
    verify_installed_dir "$out"
    ln -sfn "$vkd3d_version" "$dir/current"
    emit_result
    exit 0
fi

# Verify flex works before starting downloads.
"$flex" --version >/dev/null 2>&1 ||
    die "flex '$flex' failed to execute (install Xcode Command Line Tools)"

if test -n "$cache_dir"; then
    mkdir -p "$cache_dir"
    dl_dir=$cache_dir
else
    dl_dir="$stage/download"
    mkdir -p "$dl_dir"
fi

# 1. Resolve GNU Bison >= 3.0 (macOS ships Bison 2.3, which cannot parse vkd3d's grammars).
if test -n "$custom_bison"; then
    case "$custom_bison" in
        */*) bison=$(resolve_path "$custom_bison") ;;
        *) bison=$(command -v "$custom_bison" 2>/dev/null || true) ;;
    esac
    test -n "$bison" && test -x "$bison" ||
        die "VKD3D_SHADER_BISON='$custom_bison' is not executable"
    check_bison_version "$bison" ||
        die "VKD3D_SHADER_BISON='$bison' is older than GNU Bison 3.0"
    log "using provided Bison: $("$bison" --version | awk 'NR == 1')"
else
    fetch_pinned "$bison_sha256" "bison-$bison_version.tar.xz" \
        "https://ftpmirror.gnu.org/bison/bison-$bison_version.tar.xz" \
        "https://mirrors.kernel.org/gnu/bison/bison-$bison_version.tar.xz" \
        "https://ftp.gnu.org/gnu/bison/bison-$bison_version.tar.xz"
    log "building pinned GNU Bison $bison_version in staging directory (jobs=$jobs)"
    mkdir -p "$stage/bison-src" "$stage/bison-build" "$stage/bison-prefix"
    tar -xJf "$dl_dir/bison-$bison_version.tar.xz" -C "$stage/bison-src"
    if ! (
        cd "$stage/bison-build" &&
        LC_ALL=C CC="$cc" CFLAGS="-O2 -arch arm64" LDFLAGS="-arch arm64" \
            "$stage/bison-src/bison-$bison_version/configure" \
            --prefix="$stage/bison-prefix" \
            --disable-nls \
            --disable-yacc \
            --disable-dependency-tracking &&
        LC_ALL=C make -j"$jobs" &&
        LC_ALL=C make install
    ) >"$stage/bison-build.log" 2>&1; then
        tail -n 60 "$stage/bison-build.log" >&2 || true
        die "building pinned GNU Bison $bison_version failed"
    fi
    bison="$stage/bison-prefix/bin/bison"
    test -x "$bison" || die "staged Bison binary missing at $bison"
    check_bison_version "$bison" || die "staged Bison failed version check"
fi

# 2. Fetch and extract checksum-pinned upstream vkd3d 2.2 source tarball.
fetch_pinned "$vkd3d_sha256" "vkd3d-$vkd3d_version.tar.xz" "$vkd3d_url"
mkdir -p "$stage/src"
tar -xJf "$dl_dir/vkd3d-$vkd3d_version.tar.xz" -C "$stage/src"
src="$stage/src/vkd3d-$vkd3d_version"

for req_src in \
    Makefile.am \
    libs/vkd3d-shader/vkd3d_shader.map \
    include/private/spirv_grammar.h \
    include/vkd3d_shader.h \
    include/vkd3d_types.h \
    LICENSE \
    COPYING \
    AUTHORS; do
    test -s "$src/$req_src" || die "unexpected vkd3d tarball layout: missing $req_src"
done

# 3. Fetch checksum-pinned SPIRV-Headers files needed by libs/vkd3d-shader/spirv.c.
fetch_pinned "$spirv_h_sha256" "spirv-headers-$spirv_headers_tag-spirv.h" \
    "$spirv_headers_base/include/spirv/unified1/spirv.h"
fetch_pinned "$glsl_std_450_h_sha256" "spirv-headers-$spirv_headers_tag-GLSL.std.450.h" \
    "$spirv_headers_base/include/spirv/unified1/GLSL.std.450.h"
fetch_pinned "$spirv_license_sha256" "spirv-headers-$spirv_headers_tag-LICENSE" \
    "$spirv_headers_base/LICENSE"

spirv_inc="$stage/spirv-inc"
mkdir -p "$spirv_inc/spirv/unified1"
cp "$dl_dir/spirv-headers-$spirv_headers_tag-spirv.h" "$spirv_inc/spirv/unified1/spirv.h"
cp "$dl_dir/spirv-headers-$spirv_headers_tag-GLSL.std.450.h" "$spirv_inc/spirv/unified1/GLSL.std.450.h"
cp "$dl_dir/spirv-headers-$spirv_headers_tag-LICENSE" "$spirv_inc/LICENSE"

# 4. Derive build inputs directly from upstream Makefile.am and vkd3d_shader.map.
build="$stage/build"
mkdir -p "$build/include/private" "$build/libs/vkd3d-shader" "$build/obj"
ln -s "$src" "$build/src"
ln -s "$spirv_inc" "$build/spirv-inc"

# libvkd3d-common/blob.c implements COM ID3DBlob for libvkd3d/libvkd3d-utils,
# includes vulkan/vulkan.h via vkd3d.h, and has no callers in libvkd3d-shader.
common_srcs=$(extract_am_var "$src/Makefile.am" libvkd3d_common_la_SOURCES |
    awk '/\.c$/ && $0 != "libs/vkd3d-common/blob.c"')
shader_srcs=$(extract_am_var "$src/Makefile.am" libvkd3d_shader_la_SOURCES |
    awk '/\.c$/')
yy_srcs=$(extract_am_var "$src/Makefile.am" vkd3d_shader_yyfiles |
    awk '/\.c$/')

common_count=$(printf '%s\n' "$common_srcs" | awk 'NF { n++ } END { print n + 0 }')
shader_count=$(printf '%s\n' "$shader_srcs" | awk 'NF { n++ } END { print n + 0 }')
yy_count=$(printf '%s\n' "$yy_srcs" | awk 'NF { n++ } END { print n + 0 }')
test "$common_count" -ge 4 || die "failed to parse libvkd3d_common_la_SOURCES from Makefile.am"
test "$shader_count" -ge 15 || die "failed to parse libvkd3d_shader_la_SOURCES from Makefile.am"
test "$yy_count" -eq 4 || die "failed to parse vkd3d_shader_yyfiles from Makefile.am"

for f in $common_srcs $shader_srcs; do
    test -f "$src/$f" || die "parsed source file missing: $src/$f"
done

version_info=$(extract_am_var "$src/Makefile.am" libvkd3d_shader_la_LDFLAGS |
    awk '$0 == "-version-info" { if (getline > 0) print; exit }')
ver_cur=$(printf '%s\n' "$version_info" | awk -F: 'NF == 3 { print $1 }')
ver_rev=$(printf '%s\n' "$version_info" | awk -F: 'NF == 3 { print $2 }')
ver_age=$(printf '%s\n' "$version_info" | awk -F: 'NF == 3 { print $3 }')
case "$ver_cur:$ver_rev:$ver_age" in
    *[!0-9:]*|:*|*:*:|*::*) die "failed to parse -version-info from Makefile.am (got '$version_info')" ;;
esac
test "$ver_cur" -ge "$ver_age" || die "invalid -version-info '$version_info'"
compat_ver=$((ver_cur + 1))
current_ver="$compat_ver.$ver_rev"

extract_map_symbols "$src/libs/vkd3d-shader/vkd3d_shader.map" >"$build/vkd3d_shader.symbols"
sym_count=$(wc -l <"$build/vkd3d_shader.symbols" | awk '{ print $1 }')
test "$sym_count" -ge 20 || die "failed to parse exported symbols from vkd3d_shader.map"
grep -qx 'vkd3d_shader_compile' "$build/vkd3d_shader.symbols" ||
    die "vkd3d_shader_compile missing from parsed vkd3d_shader.map"
grep -qx 'vkd3d_shader_parse_dxbc' "$build/vkd3d_shader.symbols" ||
    die "vkd3d_shader_parse_dxbc missing from parsed vkd3d_shader.map"
awk '{ print "_" $0 }' "$build/vkd3d_shader.symbols" >"$build/vkd3d_shader.exports"

# 5. Probe host compiler/SDK capabilities to generate include/config.h and vkd3d_version.h.
probe_dir="$stage/probes"
mkdir -p "$probe_dir"
probe_cflags="-arch arm64 -std=c99 -D_DARWIN_C_SOURCE=1 -D_GNU_SOURCE=1 -D_ALL_SOURCE=1 -D_POSIX_PTHREAD_SEMANTICS=1"

probe_compile() { # name extra_flags (source on stdin)
    _pname=$1
    _pflags=$2
    cat >"$probe_dir/$_pname.c"
    "$cc" $probe_cflags $_pflags -c "$probe_dir/$_pname.c" -o "$probe_dir/$_pname.o" >/dev/null 2>&1
}

probe_link() { # name extra_flags extra_libs (source on stdin)
    _pname=$1
    _pflags=$2
    _plibs=$3
    cat >"$probe_dir/$_pname.c"
    "$cc" $probe_cflags $_pflags "$probe_dir/$_pname.c" $_plibs -o "$probe_dir/$_pname" >/dev/null 2>&1
}

# Verify pinned SPIRV-Headers satisfy vkd3d's configure.ac minimum check.
probe_compile spirv_headers "-I$spirv_inc" <<'EOF' || die "pinned SPIRV-Headers check failed"
#include "spirv/unified1/spirv.h"
#include "spirv/unified1/GLSL.std.450.h"
int check_spirv(void)
{
    return (int)SpvCapabilityDemoteToHelperInvocationEXT + (int)GLSLstd450Fma;
}
EOF

probe_compile pthread_h "" <<'EOF' || die "required <pthread.h> not available"
#include <pthread.h>
int check_pthread(void) { return (int)sizeof(pthread_mutex_t); }
EOF

config_h="$build/include/config.h"
cat >"$config_h" <<EOF
/* Generated by scripts/win64/fetch-vkd3d-shader.sh from host compiler probes. */
#ifndef _ALL_SOURCE
# define _ALL_SOURCE 1
#endif
#ifndef _DARWIN_C_SOURCE
# define _DARWIN_C_SOURCE 1
#endif
#ifndef _GNU_SOURCE
# define _GNU_SOURCE 1
#endif
#ifndef _POSIX_PTHREAD_SEMANTICS
# define _POSIX_PTHREAD_SEMANTICS 1
#endif

#define PACKAGE "vkd3d"
#define PACKAGE_NAME "vkd3d"
#define PACKAGE_STRING "vkd3d $vkd3d_version"
#define PACKAGE_TARNAME "vkd3d"
#define PACKAGE_VERSION "$vkd3d_version"
#define VERSION "$vkd3d_version"
#define STDC_HEADERS 1
#define HAVE_PTHREAD_H 1
#define HAVE_SPIRV_UNIFIED1_SPIRV_H 1
#define HAVE_SPIRV_UNIFIED1_GLSL_STD_450_H 1
EOF

for hdr_pair in \
    "dlfcn.h:HAVE_DLFCN_H" \
    "inttypes.h:HAVE_INTTYPES_H" \
    "stdint.h:HAVE_STDINT_H" \
    "stdio.h:HAVE_STDIO_H" \
    "stdlib.h:HAVE_STDLIB_H" \
    "string.h:HAVE_STRING_H" \
    "strings.h:HAVE_STRINGS_H" \
    "sys/stat.h:HAVE_SYS_STAT_H" \
    "sys/types.h:HAVE_SYS_TYPES_H" \
    "unistd.h:HAVE_UNISTD_H" \
    "wchar.h:HAVE_WCHAR_H" \
    "xlocale.h:HAVE_XLOCALE_H"; do
    _hdr=${hdr_pair%%:*}
    _mac=${hdr_pair#*:}
    if probe_compile "hdr_$_mac" "" <<EOF
#include <$_hdr>
int probe_hdr(void) { return 0; }
EOF
    then
        printf '#define %s 1\n' "$_mac" >>"$config_h"
    fi
done

if probe_link libm "" "-lm" <<'EOF'
#include <math.h>
int main(void) { volatile float x = 1.5f; return ceilf(x) < 1.0f; }
EOF
then
    printf '#define HAVE_LIBM 1\n' >>"$config_h"
fi

if probe_link builtin_clz "" "" <<'EOF'
int main(void) { volatile unsigned int x = 1; return __builtin_clz(x) == 99; }
EOF
then
    printf '#define HAVE_BUILTIN_CLZ 1\n' >>"$config_h"
fi

if probe_link builtin_ctz "" "" <<'EOF'
int main(void) { volatile unsigned int x = 1; return __builtin_ctz(x) == 99; }
EOF
then
    printf '#define HAVE_BUILTIN_CTZ 1\n' >>"$config_h"
fi

if probe_link builtin_popcount "" "" <<'EOF'
int main(void) { volatile unsigned int x = 1; return __builtin_popcount(x) == 99; }
EOF
then
    printf '#define HAVE_BUILTIN_POPCOUNT 1\n' >>"$config_h"
fi

if probe_link builtin_add_overflow "" "" <<'EOF'
int main(void) { int r = 0; return __builtin_add_overflow(1, 2, &r); }
EOF
then
    printf '#define HAVE_BUILTIN_ADD_OVERFLOW 1\n' >>"$config_h"
fi

if probe_link sync_add_and_fetch "" "" <<'EOF'
int main(void) { volatile int x = 0; return __sync_add_and_fetch(&x, 1) == 0; }
EOF
then
    printf '#define HAVE_SYNC_ADD_AND_FETCH 1\n' >>"$config_h"
fi

if probe_link sync_cas "" "" <<'EOF'
int main(void) { volatile int x = 0; return !__sync_bool_compare_and_swap(&x, 0, 1); }
EOF
then
    printf '#define HAVE_SYNC_BOOL_COMPARE_AND_SWAP 1\n' >>"$config_h"
fi

if probe_link atomic_exchange "" "" <<'EOF'
int main(void) { volatile int x = 0; return __atomic_exchange_n(&x, 1, __ATOMIC_SEQ_CST) != 0; }
EOF
then
    printf '#define HAVE_ATOMIC_EXCHANGE_N 1\n' >>"$config_h"
fi

if probe_link strtof_l "-I$build/include -Werror=implicit-function-declaration" "" <<'EOF'
#include "config.h"
#include <stdlib.h>
#ifdef HAVE_XLOCALE_H
# include <xlocale.h>
#endif
#include <locale.h>
int main(void) { locale_t l = (locale_t)0; volatile float v = strtof_l("1.0", NULL, l); (void)v; return 0; }
EOF
then
    printf '#define HAVE_STRTOF_L 1\n' >>"$config_h"
fi

if probe_link gettid "-Werror=implicit-function-declaration" "" <<'EOF'
#include <unistd.h>
int main(void) { return gettid() == 0; }
EOF
then
    printf '#define HAVE_GETTID 1\n' >>"$config_h"
fi

if probe_link pthread_threadid_np "-Werror=implicit-function-declaration" "-lpthread" <<'EOF'
#include <stdint.h>
#include <pthread.h>
int main(void) { uint64_t tid = 0; return pthread_threadid_np(NULL, &tid) != 0; }
EOF
then
    printf '#define HAVE_PTHREAD_THREADID_NP 1\n' >>"$config_h"
fi

if probe_link pthread_setname_np_1 "-Werror" "-lpthread" <<'EOF'
#include <pthread.h>
int main(void) { (void)pthread_setname_np("vkd3d"); return 0; }
EOF
then
    printf '#define HAVE_PTHREAD_SETNAME_NP_1 1\n' >>"$config_h"
elif probe_link pthread_setname_np_2 "-Werror" "-lpthread" <<'EOF'
#include <pthread.h>
int main(void) { (void)pthread_setname_np(pthread_self(), "vkd3d"); return 0; }
EOF
then
    printf '#define HAVE_PTHREAD_SETNAME_NP_2 1\n' >>"$config_h"
fi

prefix_map_flags=
if probe_compile prefix_map "-ffile-prefix-map=$src=vkd3d-$vkd3d_version" <<'EOF'
int probe_map(void) { return 0; }
EOF
then
    prefix_map_flags="-ffile-prefix-map=src=vkd3d-$vkd3d_version"
fi

printf '#define VKD3D_VCS_ID ""\n' >"$build/include/private/vkd3d_version.h"

# 6. Generate lexer/parser C sources using upstream Bison/Flex commands.
log "generating HLSL and preprocessor parsers/lexers"
(
    cd "$build" &&
    LC_ALL=C "$bison" -d -o libs/vkd3d-shader/preproc.tab.c src/libs/vkd3d-shader/preproc.y &&
    LC_ALL=C "$flex" -o libs/vkd3d-shader/preproc.yy.c src/libs/vkd3d-shader/preproc.l &&
    LC_ALL=C "$bison" -d -o libs/vkd3d-shader/hlsl.tab.c src/libs/vkd3d-shader/hlsl.y &&
    LC_ALL=C "$flex" -o libs/vkd3d-shader/hlsl.yy.c src/libs/vkd3d-shader/hlsl.l
) || die "Bison/Flex parser generation failed"

for gen_f in \
    libs/vkd3d-shader/preproc.tab.c \
    libs/vkd3d-shader/preproc.tab.h \
    libs/vkd3d-shader/preproc.yy.c \
    libs/vkd3d-shader/hlsl.tab.c \
    libs/vkd3d-shader/hlsl.tab.h \
    libs/vkd3d-shader/hlsl.yy.c; do
    test -s "$build/$gen_f" || die "generated parser/lexer file missing: $gen_f"
done

# 7. Compile object files via a standard POSIX Makefile (compatible with macOS make 3.81).
all_objs=
mk="$build/Makefile"
cat >"$mk" <<EOF
CC := $cc
CPPFLAGS := -Iinclude -Iinclude/private -Ilibs/vkd3d-shader -Isrc/include -Isrc/include/private -Ispirv-inc
COMMON_CFLAGS := -arch arm64 -std=c99 -O2 -fPIC -fno-common -fvisibility=hidden -Wall -D_WIN32_WINNT=0x0600 $prefix_map_flags
SHADER_CFLAGS := \$(COMMON_CFLAGS) -DLIBVKD3D_SHADER_SOURCE -DVKD3D_DEBUG_ENV=VKD3D_SHADER_DEBUG -Isrc/libs/vkd3d-shader

.PHONY: all
EOF

rules="$build/Makefile.rules"
: >"$rules"

for f in $common_srcs; do
    obj="obj/${f%.c}.o"
    mkdir -p "$build/$(dirname "$obj")"
    all_objs="$all_objs $obj"
    printf '%s: src/%s\n\t$(CC) $(CPPFLAGS) $(COMMON_CFLAGS) -c $< -o $@\n' "$obj" "$f" >>"$rules"
done

for f in $shader_srcs; do
    obj="obj/${f%.c}.o"
    mkdir -p "$build/$(dirname "$obj")"
    all_objs="$all_objs $obj"
    printf '%s: src/%s\n\t$(CC) $(CPPFLAGS) $(SHADER_CFLAGS) -c $< -o $@\n' "$obj" "$f" >>"$rules"
done

for f in $yy_srcs; do
    obj="obj/${f%.c}.o"
    mkdir -p "$build/$(dirname "$obj")"
    all_objs="$all_objs $obj"
    printf '%s: %s\n\t$(CC) $(CPPFLAGS) $(SHADER_CFLAGS) -Wno-unused-function -Wno-unneeded-internal-declaration -c $< -o $@\n' "$obj" "$f" >>"$rules"
done

printf 'all:%s\n\n' "$all_objs" >>"$mk"
cat "$rules" >>"$mk"

log "compiling libvkd3d-shader $vkd3d_version objects (jobs=$jobs)"
if ! (cd "$build" && make -j"$jobs" -s all) >"$stage/compile.log" 2>&1; then
    cat "$stage/compile.log" >&2 || true
    die "compiling libvkd3d-shader objects failed"
fi

# 8. Link relocatable native arm64 libvkd3d-shader.dylib with exact upstream symbol list.
log "linking libvkd3d-shader.dylib (compat $compat_ver, current $current_ver)"
if ! (
    cd "$build" &&
    "$cc" -arch arm64 -dynamiclib \
        -install_name "@rpath/libvkd3d-shader.dylib" \
        -compatibility_version "$compat_ver" \
        -current_version "$current_ver" \
        -Wl,-undefined,error \
        -Wl,-exported_symbols_list,vkd3d_shader.exports \
        -Wl,-dead_strip \
        -o libvkd3d-shader.dylib \
        $all_objs -lm -lpthread
) >"$stage/link.log" 2>&1; then
    cat "$stage/link.log" >&2 || true
    die "linking libvkd3d-shader.dylib failed"
fi

if ! codesign --verify --strict "$build/libvkd3d-shader.dylib" >/dev/null 2>&1; then
    codesign --force --sign - "$build/libvkd3d-shader.dylib" ||
        die "ad-hoc codesign failed for libvkd3d-shader.dylib"
fi

# 9. Stage deliverables, licenses, metadata, and verify everything before installing.
install_dir="$stage/install"
mkdir -p "$install_dir/include" "$install_dir/licenses"
cp "$build/libvkd3d-shader.dylib" "$install_dir/libvkd3d-shader.dylib"
cp "$src/include/vkd3d_shader.h" "$src/include/vkd3d_types.h" "$install_dir/include/"
cp "$src/LICENSE" "$install_dir/licenses/vkd3d-LICENSE"
cp "$src/COPYING" "$install_dir/licenses/vkd3d-COPYING"
cp "$src/AUTHORS" "$install_dir/licenses/vkd3d-AUTHORS"
cp "$spirv_inc/LICENSE" "$install_dir/licenses/SPIRV-Headers-LICENSE"
cp "$build/vkd3d_shader.symbols" "$install_dir/EXPORTS.txt"

dylib_sha256=$(sha256_file "$install_dir/libvkd3d-shader.dylib")
cc_ver=$("$cc" --version 2>&1 | awk 'NR == 1')
bison_ver=$("$bison" --version 2>&1 | awk 'NR == 1')
flex_ver=$("$flex" --version 2>&1 | awk 'NR == 1')

cat >"$install_dir/MANIFEST.txt" <<EOF
vkd3d_version=$vkd3d_version
vkd3d_url=$vkd3d_url
vkd3d_sha256=$vkd3d_sha256
vkd3d_license=LGPL-2.1-or-later
spirv_headers_tag=$spirv_headers_tag
spirv_headers_commit=$spirv_headers_commit
spirv_h_sha256=$spirv_h_sha256
glsl_std_450_h_sha256=$glsl_std_450_h_sha256
spirv_license_sha256=$spirv_license_sha256
spirv_headers_license=MIT/Khronos
bison_tool=$bison_ver
flex_tool=$flex_ver
compiler=$cc_ver
host=$host_sm
abi_version_info=$version_info
compat_version=$compat_ver
current_version=$current_ver
dylib_sha256=$dylib_sha256
EOF

(
    cd "$install_dir" &&
    shasum -a 256 \
        libvkd3d-shader.dylib \
        include/vkd3d_shader.h \
        include/vkd3d_types.h \
        licenses/vkd3d-LICENSE \
        licenses/vkd3d-COPYING \
        licenses/vkd3d-AUTHORS \
        licenses/SPIRV-Headers-LICENSE \
        EXPORTS.txt
) >"$install_dir/SHA256SUMS"

log "verifying Mach-O architecture, dependencies, exports, signature, and HLSL -> DXBC smoke test"
verify_installed_dir "$install_dir"

printf '%s\n' "$build_stamp" >"$install_dir/.complete"

# 10. Atomically install into versioned directory and update current symlink.
backup=
if test -e "$out"; then
    backup="$stage/old-$vkd3d_version"
    mv "$out" "$backup"
fi
mv "$install_dir" "$out"
ln -sfn "$vkd3d_version" "$dir/current"

emit_result
