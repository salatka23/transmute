# Optional macOS arm64 `libvkd3d-shader.dylib` Setup for Win64

`scripts/win64/fetch-vkd3d-shader.sh` builds and smoke-verifies a native Apple Silicon (`arm64`) `libvkd3d-shader.dylib` from checksum-pinned authentic upstream sources so Transmute's Win64 runtime can optionally `dlopen()` it for HLSL-to-DXBC compilation via `TRANSMUTE_VKD3D_SHADER` (mirroring `scripts/win64/fetch-moltenvk.sh` and `TRANSMUTE_MOLTENVK`).

Nothing third-party is committed to the repository, installed into system directories, or redistributed. All outputs live under the git-ignored `artifacts/tools/vkd3d-shader/` directory (or a caller-selected `--output-dir`), and temporary build/staging directories are removed automatically on exit.

## Host Prerequisites (`macos-15`)

- Native Apple Silicon (`Darwin arm64`) shell
- Stock macOS 15 + Xcode Command Line Tools (`cc`, `flex`, `make`, `m4`, `curl`, `tar`, `shasum`, `nm`, `otool`, `lipo`, `codesign`, `awk`, `sed`, `mktemp`)
- **No** root privileges, **no** Homebrew packages, **no** `pkg-config`, **no** Vulkan-Headers, **no** CPAN Perl `JSON`, and **no** GNU Make 4.3+

## Checksum-Pinned Upstream Inputs

| Component | Version / Pin | License | Upstream URL | SHA-256 |
|---|---|---|---|---|
| WineHQ vkd3d | `2.2` | LGPL-2.1-or-later | `https://dl.winehq.org/vkd3d/source/vkd3d-2.2.tar.xz` | `6f8cdbfc52e36eb74ab6aff42b1e958c3d9af912ab8f23d16d63711f2bab051b` |
| Khronos `SPIRV-Headers` (`spirv.h`) | `vulkan-sdk-1.4.357.0` (`29981f65241605e08b0ede4cfeb999fe3b723c6a`) | MIT / Khronos | `https://raw.githubusercontent.com/KhronosGroup/SPIRV-Headers/29981f65241605e08b0ede4cfeb999fe3b723c6a/include/spirv/unified1/spirv.h` | `a34dcfaad598f5ffdd0127300e2a2a9ab7f58f0a598a9e8ba4ac9d751d851234` |
| Khronos `SPIRV-Headers` (`GLSL.std.450.h`) | `vulkan-sdk-1.4.357.0` (`29981f65241605e08b0ede4cfeb999fe3b723c6a`) | MIT / Khronos | `https://raw.githubusercontent.com/KhronosGroup/SPIRV-Headers/29981f65241605e08b0ede4cfeb999fe3b723c6a/include/spirv/unified1/GLSL.std.450.h` | `d18a932ee97c268a57e33134651d554dbe71a5654b975e89e9e9487fa59ac9df` |
| Khronos `SPIRV-Headers` (`LICENSE`) | `vulkan-sdk-1.4.357.0` (`29981f65241605e08b0ede4cfeb999fe3b723c6a`) | MIT / Khronos | `https://raw.githubusercontent.com/KhronosGroup/SPIRV-Headers/29981f65241605e08b0ede4cfeb999fe3b723c6a/LICENSE` | `ea43b1de38a6f90c488800d66dec1ed671e68cda530266bc96951fb5b6307613` |
| GNU Bison (build-time tool only) | `3.8.2` | GPL-3.0-or-later + Bison Parser Exception | `https://ftpmirror.gnu.org/bison/bison-3.8.2.tar.xz` (+ kernel.org / ftp.gnu.org mirrors) | `9bba0214ccf7f1079c5d59210045227bcf619519840ebfa80cd3849cff5a5bf2` |

Why GNU Bison 3.8.2 is staged at build time: macOS ships Bison 2.3, while vkd3d's `hlsl.y` and `preproc.y` require Bison 3.x directives (`%code requires`, `%define api.prefix`, `%define api.pure full`). Bison 3.8.2 is built inside the temporary staging directory (matching `scripts/win64/fetch-winetest.sh`), never installed to the system, never linked into `libvkd3d-shader.dylib`, and removed when staging cleans up. Callers with an existing Bison >= 3.0 can optionally pass `VKD3D_SHADER_BISON=/path/to/bison`.

## How Upstream Build Definitions Are Used

The script does **not** run vkd3d's top-level `./configure && make` directly because on stock `macos-15`:

1. `configure` unconditionally requires CPAN Perl `JSON` (macOS ships `JSON::PP`), even though the official `vkd3d-2.2.tar.xz` release tarball already includes pre-generated `include/private/spirv_grammar.h`.
2. `configure` unconditionally requires `vulkan/vulkan.h` >= 1.3.228 and `libvulkan`/`libMoltenVK`, which are only used by `libvkd3d` (not `libvkd3d-shader`).
3. `configure` unconditionally requires `pkg-config`, which is not installed on stock macOS without Homebrew and is unused when `--without-spirv-tools`.
4. `Makefile.in` uses GNU Make 4.3+ grouped target syntax (`&:`), which macOS `/usr/bin/make` (GNU Make 3.81) does not support.

Instead, `fetch-vkd3d-shader.sh` consumes the authoritative upstream build metadata directly from the verified `vkd3d-2.2` tarball without modifying upstream sources:

- Parses `libvkd3d_common_la_SOURCES` (excluding `libs/vkd3d-common/blob.c`, which implements COM `ID3DBlob` for `libvkd3d`/`libvkd3d-utils`, pulls in `vulkan/vulkan.h`, and has zero callers in `libvkd3d-shader`), `libvkd3d_shader_la_SOURCES`, `vkd3d_shader_yyfiles`, and `-version-info` (`21:0:20` -> Darwin `-compatibility_version 22 -current_version 22.0`) directly from upstream `Makefile.am`.
- Parses the 23 public C ABI symbols directly from upstream `libs/vkd3d-shader/vkd3d_shader.map` and enforces them via `-fvisibility=hidden -Wl,-exported_symbols_list,... -Wl,-undefined,error`.
- Generates `include/config.h` from real host compiler/SDK feature probes (including `<xlocale.h>`, `strtof_l`, `pthread_threadid_np`, 1-arg `pthread_setname_np`, atomics/builtins, and `SpvCapabilityDemoteToHelperInvocationEXT`).
- Links a relocatable Mach-O arm64 dylib with `-install_name @rpath/libvkd3d-shader.dylib` and verifies its ad-hoc code signature.

## Usage

```sh
# Build (or reuse verified cached build) and smoke-verify:
./scripts/win64/fetch-vkd3d-shader.sh

# Capture the absolute dylib path directly for TRANSMUTE_VKD3D_SHADER:
export TRANSMUTE_VKD3D_SHADER="$(./scripts/win64/fetch-vkd3d-shader.sh --print-path)"

# Re-verify an existing build (checksums, Mach-O checks, HLSL -> DXBC smoke check):
./scripts/win64/fetch-vkd3d-shader.sh --verify-only

# Force a clean rebuild:
./scripts/win64/fetch-vkd3d-shader.sh --force
```

Optional environment variables:

- `VKD3D_SHADER_DIR` (or `--output-dir DIR`): override output root (default: `artifacts/tools/vkd3d-shader`).
- `VKD3D_SHADER_CACHE_DIR`: optional directory for caching verified upstream archives across rebuilds.
- `VKD3D_SHADER_BISON`: optional path to an existing GNU Bison >= 3.0 binary.
- `VKD3D_SHADER_JOBS`: parallel compile jobs (default: `sysctl -n hw.ncpu`).
- `VKD3D_SHADER_CC` / `VKD3D_SHADER_FLEX`: compiler / flex overrides.

## Output Layout

```text
artifacts/tools/vkd3d-shader/
├── current -> 2.2
└── 2.2/
    ├── .complete                      # Build stamp (version + pins + ABI rev)
    ├── EXPORTS.txt                    # Sorted 23 public symbols from vkd3d_shader.map
    ├── MANIFEST.txt                   # Pinned input URLs, SHA-256s, host toolchain, dylib SHA-256
    ├── SHA256SUMS                     # Relative SHA-256 manifest verified on every reuse
    ├── include/
    │   ├── vkd3d_shader.h             # Matching upstream public header
    │   └── vkd3d_types.h
    ├── libvkd3d-shader.dylib          # Native arm64 relocatable dylib (@rpath/libvkd3d-shader.dylib)
    └── licenses/
        ├── SPIRV-Headers-LICENSE      # Khronos MIT license
        ├── vkd3d-AUTHORS
        ├── vkd3d-COPYING
        └── vkd3d-LICENSE              # Full LGPL-2.1 text
```

## Verification Performed by the Script

Before atomically installing (and on every cached reuse or `--verify-only` run), the script enforces:

1. `SHA256SUMS` check across the dylib, headers, licenses, and `EXPORTS.txt`.
2. `lipo -archs` equals `arm64`.
3. `otool -D` equals `@rpath/libvkd3d-shader.dylib`, and `otool -L` contains only system `/usr/lib/` dependencies (no `/opt/homebrew/` or `/usr/local/` leakage).
4. `nm -gU` exported symbol set matches upstream `libs/vkd3d-shader/vkd3d_shader.map` 1-to-1 (all 23 symbols present, zero extra exports).
5. `codesign --verify --strict` passes.
6. C99 dynamic-loading smoke test (`dlopen` + `dlsym`, no static linking, no custom crypto):
   - Verifies `vkd3d_shader_get_version()` reports `2.2` and HLSL -> DXBC_TPF support.
   - Compiles real HLSL `vs_4_0` (cbuffer + `float4x4` + `mul`) and `ps_4_0` (`Texture2D` + `sampler` + `.Sample()` + preprocessor macro) via exported `vkd3d_shader_compile()`.
   - Verifies each output starts with `DXBC`, passes normal checksum-validated `vkd3d_shader_parse_dxbc(&code, 0, &desc, &msgs)`, has a nonzero 16-byte container checksum matching the DXBC header bytes, and contains `ISGN`, `OSGN`, and `SHDR`/`SHEX` sections.
   - Verifies normal `vkd3d_shader_parse_dxbc(..., 0, ...)` rejects both a 1-bit checksum flip and a 1-bit payload flip.
   - Verifies invalid HLSL fails compilation with non-empty diagnostic messages.

## Parent CI Integration (`macos-15`)

```yaml
- name: Cache vkd3d-shader
  uses: actions/cache@v4
  with:
    path: artifacts/tools/vkd3d-shader
    key: win64-vkd3d-shader-arm64-${{ hashFiles('scripts/win64/fetch-vkd3d-shader.sh') }}

- name: Build and verify vkd3d-shader (optional HLSL compiler)
  run: |
    dylib="$(./scripts/win64/fetch-vkd3d-shader.sh --print-path)"
    echo "TRANSMUTE_VKD3D_SHADER=$dylib" >> "$GITHUB_ENV"
```

## Licensing Notes

`vkd3d` is licensed under **LGPL-2.1-or-later**; `SPIRV-Headers` is under the **Khronos MIT** license; `GNU Bison` is a build-time parser generator under **GPL-3.0-or-later with the Bison Parser Exception** and is not linked into or distributed with `libvkd3d-shader.dylib`. Transmute does not commit, statically link, or redistribute `libvkd3d-shader.dylib`; the library is built locally from unmodified upstream source into the git-ignored `artifacts/` tree and loaded dynamically via `dlopen()` when `TRANSMUTE_VKD3D_SHADER` is configured.
