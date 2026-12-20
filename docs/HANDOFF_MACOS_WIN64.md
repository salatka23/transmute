# Transmute on Apple Silicon

The local branch `feat/macos-win64-runtime` starts at `00745dbc881526e921e6771143c6ae0dfd6969ad` in `~/Developer/transmute`. No changes were pushed. The working directory for the commands below is the repository root.

## Host baseline

On 2026-12-20 this Mac reported macOS 27.0 (26A428), Darwin 27.0.0, Apple M1, 4 performance and 4 efficiency cores, 16 GiB RAM, zero swap used, 42 GiB free and 16,384-byte host pages. The shell, compiler and runner use arm64. No general Rosetta executable, oahd process or RosettaUpdateAuto receipt was present. The Linux-specific directory alone is insufficient. Track B is disabled.

Command Line Tools at `/Library/Developer/CommandLineTools` supply SDK 27.0 and Apple Clang 21.0.0. Git 2.54.0, CMake 3.29.0, Ninja 1.13.1 and Python 3.13.7 were installed. Homebrew 4.6.19 rejected this OS during a dry run. The bootstrap script verifies the official LLVM 21.1.8 macOS ARM64 archive by SHA-256 and keeps its cross tools in ignored `artifacts/tools/llvm`. No Microsoft SDK, system configuration changes or administrator credentials are needed.

## Reproduce

```sh
cd ~/Developer/transmute
arch -arm64 /bin/zsh
./scripts/win64/bootstrap-llvm.sh
cmake -S . -B build-darwin -G Ninja -DCMAKE_BUILD_TYPE=Release -DTRANSMUTE_DARWIN_WIN64=ON
cmake --build build-darwin -j4
ctest --test-dir build-darwin --output-on-failure
git log --oneline 00745dbc..HEAD
```

The opt-in build is isolated from the original Windows and Linux paths. Ad-hoc and hardened local signing with just `com.apple.security.cs.allow-jit` both executed generated code, including 2,048 concurrent publications. The software VM keeps guest bytes non-executable and enforces 4 KiB permissions on every access. Cross-page writes, guard faults, remapping, cache generations and 20,000 atomic updates passed. The first Release build had 4 passing tests, 0 failures and 0 skips. The toolchain test links and inspects a freestanding AMD64 PE32+ executable.

Pending work includes guest execution, Windows services and paired measurements. No application or throughput result is claimed by this initial checkpoint.

## Bring-up checkpoints

* `41e0c350` introduced the isolated build and 4 KiB VM. The linked PE and integer oracle checkpoint has 8 passing CTests. The loader exercises 4,608 truncations, malformed directories, actual Clang TLS, regular and delay IATs, exports and rebasing. The oracle checks 524,288 independent byte arithmetic and flag cases.
* Run `sh tests/win64/host/compat_probe.sh build-darwin` with SDK 27. Both local signing configurations report the two cross-architecture entitlements absent. The support query returns 1 for x86_64, but setting the 4 KiB spawn attribute returns 0 followed by spawn error 88 (EBADMACHO). The x86 layout variant also fails with 88. Mapping at 0x7ffe0000 reports Mach error 1, TSO via thread_set_x86_64_compat(1) reports 5, and the x18 mode switch reports enabled and restored in an isolated child. The runner uses none of those extensions. The alt-stack probe observed SIGBUS (10/1) on an RX JIT write, PROT_NONE guard and protected SMC write, SIGSEGV (11/2) for an unmapped read, and SIGILL (4/2) for UDF.

## M1 compute

`9ebe69ff` integrated the native integer oracle, PE loader and host fault probes. The next checkpoint executes the locally linked x64 PE in both engines. Run these commands after the Release build.

```sh
build-darwin/transmute-win64 --engine jit --stats --arg 7 --arg 42 build-darwin/fixtures/compute.exe
build-darwin/win64_bench build-darwin/fixtures/kernel.exe jit
build-darwin/win64_bench build-darwin/fixtures/kernel.exe interp
```

The example intentionally returns Windows code 1511775106 (shell status 130), with 1 JIT block, 10 translated instructions and 0 interpreted. CTest compares five input pairs and checks PC, all GPRs, flags and full exit codes. The seed 0xb10c2026 differential also ran under hardened signing. The benchmark uses the same Clang 21.1.8 source and -O2 switches for both targets. Each sample mixes 262,144 dependent rounds to 0xbe5145d0. Nine paired warm calls alternate AB and BA after a cold first call, excluding PE load. Percent is the median of 100 × native / translated. Totals include the cold call. Peak RSS is for each benchmark process including native code.

| Baseline engine | ARM64 median µs | Guest cold µs | Guest median µs | Native % (min–max) | JIT instructions | Interpreted | Fallback | Peak RSS bytes |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| JIT | 493.500 | 36071.125 | 16204.291 | 3.050 (2.718–3.580) | 20971570 | 0 | 0 | 1769472 |
| Interpreter | 490.959 | 130521.250 | 124165.167 | 0.396 (0.385–0.413) | 0 | 20971570 | 0 | 1753088 |

The unlinked JIT spent one dispatch per loop iteration. Next steps are native loop links with precise flags, service and DLL dispatch, then TLS and guest-JIT regression fixtures.

Clean M1 Release verification of the staged tree passed all 11 CTests with no failures or skips.

## Register-loop optimization

`ea132e61` is the M1 baseline. `a363b9ef` adds independent SIMD, file and unwind tests. The loop compiler keeps register-only, single-entry loops in A64 registers, folds shift/XOR and multiply/add pairs with dead intermediate flags, and reconstructs arithmetic flags including incoming carry at the exit. It polls the instruction budget and code generations at least every 4,096 iterations. 27 loop variants compare final and budget-limited CPU states with the interpreter. This specialization does not apply to memory-heavy workloads.

In a dedicated session with all workers paused, byte-identical PE and ARM object inputs were measured in baseline, candidate, candidate, baseline order. Each run has nine alternating pairs. Baseline medians were 3.149% and 3.818%. Candidate medians were 96.583% (76.471–112.876%) and 96.689% (91.773–100.268%). Both completed 20,971,570 guest instructions across ten calls. Dispatcher entries fell from 2,621,460 to 670. The second candidate had 527.083 µs native, 628.291 µs cold JIT and 545.500 µs warm JIT, 1,802,240 bytes peak RSS, 4 cold translations, 0 warm translations, 0 interpreter instructions and 0 fallbacks. Interpreter median was 0.399% (0.394–0.425%), 494.042 µs native, 125,871.709 µs cold and 123,804.042 µs warm, 1,769,472 bytes peak RSS. The first unisolated candidate run had a 49–150% spread and is excluded from the performance decision.

## M2 modules and native services

`9523f702` links scalar register loops. `eaf4d5f5` adds NEON, VM and file adapters. The M2 clean Release build passed 20 CTests with no failures or skips. Run `build-darwin/transmute-win64 --engine jit --stats build-darwin/fixtures/modules.exe`. The output is `DLL 108/73; callbacks 2; Win64 OK`, exit 0. Both engines match on GPRs, XMM, MXCSR, RIP and RFLAGS. The JIT executed 320 guest instructions with 0 fallback, made 21 native service calls and 6 host-to-guest calls (4 DLL notifications and 2 nested callbacks). Tests cover a forced DLL rebase, stack arguments, by-name and ordinal lookup, dynamic unload, last error, WriteFile and ExitProcess. Official 7-Zip Extra 26.06 was fetched to ignored artifacts and verified. The runner reaches msvcrt!__set_app_type. Next are SEH/threads/TLS, the FX guest-code corpus and CRT/process initialization for the real CLI.

## M3 threads, exceptions and self-modifying code

`723a0136` is the EXE and DLL checkpoint. The next clean Release build passed 28/28 tests with zero skips, including a separate hardened copy of the complete runner. Reproduce with `build-darwin/transmute-win64 --engine jit --stats build-darwin/fixtures/jit_smc.exe`. The unmodified FX program body and checked-in expected output tested 56,234 translated instructions, 2,007 code invalidations, zero interpreted instructions and zero fallback. Repeat with `--engine interp` for the reference. The other PE cases are `threads_tls.exe` (worker, TEB, 100 dynamic TLS slots, four static TLS callbacks, two FLS destructors), `seh.exe` (VEH, SEH unwind, filter/finally, hardware access and one-shot guard faults) and `file_io.exe` (a Unicode path and 200,004 independently verified bytes). File tests use fresh prefixes. The corpus cases other than jit_smc use new freestanding equivalents. 7-Zip now reaches kernel32!IsProcessorFeaturePresent. Next are process pipes, text and time APIs, and a verified archive extraction.

## M4 portable 7-Zip, pipes and persistent registry

`3f353e92` passed the M3 suite. `610fd332` adds child processes and atomics, `319b2c64` covers scalar FP conversions, `646b3789` fixes inherited pipe peeks and `930cd8ef` lowers rotates and SIMD masks. The M4 clean Release tree passed 34/34 tests, zero skips. Enable the pinned third-party test by fetching its private artifact **before** configuring CMake.

```sh
./scripts/win64/fetch-7zip.sh
cmake -S . -B build-darwin -G Ninja -DCMAKE_BUILD_TYPE=Release -DTRANSMUTE_DARWIN_WIN64=ON
cmake --build build-darwin -j4
ctest --test-dir build-darwin -V -R 'win64_m4_'
python3 tests/win64/real_cli.py build-darwin/transmute-win64 artifacts/win64/7zip/x64/7za.exe build-darwin
```

[Official 7-Zip Extra 26.06](https://github.com/ip7z/7zip/releases/tag/26.06) x64 7za.exe has SHA-256 `dd3757f31c97e33776f2590317d4fb12f2da075db3dbb1e3f94d0f2a01d84ffa`. No Windows binaries are tracked. Both engines extract three owned ZIP members (6,896 bytes) to a fresh prefix, including a nested Unicode name, with matching SHA-256 values. A second invocation creates a Deflate ZIP that Python verifies independently. Extraction exited 0 with 377,033 JIT instructions, 4,265 service calls, 0 interpreted and 0 fallback. The parent/child test preserves a 32-bit 0xbadc0ffe exit and distinct stdin, stdout and stderr. Registry creation, reopen, deletion and isolation use eight launches across four prefixes. The virtual token remains non-elevated. Creating a multi-file 7z archive separately reaches msvcrt!_CxxThrowException. A first Notepad++ 8.9.9.1 probe reached dbghelp!ImageNtHeader. Next are hidden AppKit editing, resource APIs, and the installer cycle.
