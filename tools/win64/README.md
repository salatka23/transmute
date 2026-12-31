# `jitlab` — Local Windows ARM64 JIT Analysis & Differential Harness

`jitlab` compiles `src/win64/jit/*`, `src/win64/x64/*`, and `src/a64.cpp` (`transmute::ReferenceEngine`) natively on Windows with Clang 19.1.5 so you can lower x64 blocks to ARM64, measure code size and helper-call overhead, disassemble emitted ARM64, and differentially verify architectural state against `src/win64/x64/interpret.cpp` without needing an Apple Silicon machine.

## Files

- `tools/win64/build_jitlab.ps1` — Incremental parallel build script (`-std=c++20 -O2`, caches `.obj` + `.d` depfiles in `build-jitlab/obj/`, generates a minimal `<os/lock.h>` shim in `build-jitlab/shim_include/` without modifying any repository files, links with `lld-link` when available).
- `tools/win64/jitlab.cpp` — Self-contained Windows host shim (`Memory`, `MemoryFault`, `JitArena`, 128-bit division builtins), built-in 20-block x64 benchmark/differential corpus, ARM64 static analyzer, `llvm-objdump` disassembler bridge, and `ReferenceEngine` differential verifier.
- `build-jitlab/` — Out-of-tree build directory (ignored by `.gitignore` via `/build-*/`).

## Quick Start

```powershell
# Build (cold build compiles 17 TUs in parallel; incremental rebuilds reuse build-jitlab/obj/)
powershell -ExecutionPolicy Bypass -File tools/win64/build_jitlab.ps1

# Build and run the full corpus (plain + ordered/TSO modes + differential execution)
powershell -ExecutionPolicy Bypass -File tools/win64/build_jitlab.ps1 -Run

# Force a clean rebuild
powershell -ExecutionPolicy Bypass -File tools/win64/build_jitlab.ps1 -Clean
```

Override the compiler path via `-ClangPath <path>` or `$env:CLANGXX` (defaults to `D:\dev\transmute\artifacts\tools\llvm\bin\clang++.exe`).

## Usage Examples

```powershell
# Full corpus table (plain + ordered/TSO)
.\build-jitlab\jitlab.exe

# Include linked=true code sizes alongside standalone blocks
.\build-jitlab\jitlab.exe --linked

# Machine-readable JSON report (for regression diffing / CI snapshots)
.\build-jitlab\jitlab.exe --json > build-jitlab\baseline.json

# Disassemble a specific corpus block via llvm-objdump
.\build-jitlab\jitlab.exe --filter simd_avx2_scan --mode plain --disasm

# Lower, disassemble, and differentially verify arbitrary x64 hex bytes
.\build-jitlab\jitlab.exe --hex "c5 fe 6f 06 c5 fd 74 ca c5 fd d7 c1 85 c0 75 14" --disasm

# Force every inline flat memory access through the slow checked trampoline
.\build-jitlab\jitlab.exe --checked

# Lower linked blocks for the guarded alias, and run them with every guarded
# access succeeding and with every one faulting
.\build-jitlab\jitlab.exe --guard

# Lower & analyze only (skip ReferenceEngine execution)
.\build-jitlab\jitlab.exe --no-exec
```

## Reported Metrics

- **`x64B` / `Insn`**: Guest x64 byte count and decoded instruction count.
- **`Hot` / `Cold` / `Tot`**: Emitted ARM64 32-bit word counts split at the block's main `RET` (`0xd65f03c0`), separating the hot body (and standalone wrapper) from out-of-line slow-path & fault stubs. (`--linked` also reports `LnkTot`, excluding the standalone wrapper.)
- **`W/In`**: Total ARM64 words per guest x64 instruction.
- **`vIO` / `cFP` / `sMm` / `Oth`**: Static helper call-site counts classified by `jit::Frame` field offset (`vector_io`, `fp_status`/`commit_fp`, `flat_slow`/`load`/`store`, and other helpers such as `flags`/`trap`/`divide`/`atomic`).
- **`Hash(FNV64)`**: Deterministic relocation-normalized FNV-1a 64-bit hash over the emitted ARM64 words (`MOVZ`/`MOVK` chains targeting the guest code page are normalized to base-relative offsets).
- **`Diff` / `A64Op`**: Differential verification status (`PASS`, `FAIL`, `UNSUP_A64`, `ERR`, `SKIP`) comparing all 16 GPRs, `RIP`, `RFLAGS`, `MXCSR`, `XMM0..15`, `YMM_HI0..15`, and guest stack/data memory against `win64::interpret`, plus dynamic ARM64 instructions executed in `ReferenceEngine`.
