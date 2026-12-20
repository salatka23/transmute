# Transmute for Apple Silicon

Work on `feat/macos-win64-runtime` in `~/Developer/transmute` started at upstream `00745dbc881526e921e6771143c6ae0dfd6969ad`. All commits are local. The opt-in target has its own Darwin VM, PE loader, Win64 ABI, x64 interpreter, ARM64 translator and native services. No host x64 execution is required. This is a compatibility prototype for known test inputs. Use only trusted programs and disposable prefixes.

**Latest clean Release gate** at `9da684ec` passed 86, failed 0, skipped 0 in 37.87 s including the official x64 7-Zip application test. Ten exception and ABI tests passed after `6544bc62` and 22 GUI, installer and exception tests after `0309a9f`. Run these commands from the repository root.

```sh
cd ~/Developer/transmute
arch -arm64 /bin/zsh
./scripts/win64/bootstrap-llvm.sh
./scripts/win64/fetch-7zip.sh
cmake -S . -B build-darwin -G Ninja -DCMAKE_BUILD_TYPE=Release -DTRANSMUTE_DARWIN_WIN64=ON
cmake --build build-darwin -j4
ctest --test-dir build-darwin --output-on-failure
git log --oneline 00745dbc..HEAD
```

Choose a new build directory for a fresh test. The 7-Zip test registers only if the pinned binary is present at configure time. The runner alone builds without LLVM cross tools with `-DBUILD_TESTING=OFF`. Build output, tool packages, prefixes, archives and all third-party executables stay under ignored paths.

## Real x64 workload

```sh
python3 tests/win64/real_cli.py build-darwin/transmute-win64 artifacts/win64/7zip/x64/7za.exe build-darwin
```

[Official 7-Zip Extra 26.06](https://github.com/ip7z/7zip/releases/tag/26.06) x64 `7za.exe` has SHA-256 `dd3757f31c97e33776f2590317d4fb12f2da075db3dbb1e3f94d0f2a01d84ffa`. Both engines extract a Deflate ZIP into an empty prefix and verify SHA-256 for 6,896 bytes across three files including a nested Unicode name and an empty file. Both create ZIP and multi-file 7z archives, read independently with Python and macOS tar. A measured extraction exited 0 after 377,033 JIT instructions and 4,265 native calls with zero interpreter instructions or fallback. ZIP creation ran 646,912 translated instructions and 7z creation ran 1,266,004. The optional `--cache` reduced fresh translations on the archive test from 8,456 to 16, restoring 8,440 authenticated code blocks. Tests cover a changed image, damaged cache and key rotation. Only eligible read-only image blocks persist. Guest-generated code is always revalidated in memory.

## Reproducible checkpoints

```sh
b=build-darwin
$b/transmute-win64 --engine jit --stats --arg 7 --arg 42 $b/fixtures/compute.exe
$b/transmute-win64 --engine jit --stats $b/fixtures/modules.exe
$b/transmute-win64 --engine jit --stats $b/fixtures/jit_smc.exe
$b/transmute-win64 --engine jit --stats $b/fixtures/triangle.exe
ctest --test-dir "$b" -V -R 'win64_m[3456]_'
```

| Local commit | Verified capability |
|---|---|
| `41e0c350`, `9ebe69ff` | Native MAP_JIT, guarded 4 KiB VM, signed probes, PE32+ relocation and TLS, 4,608 truncated images and 524,288 independent byte arithmetic and flag cases |
| `ea132e61`, `9523f702`, `eaf4d5f5` | M1, five compute inputs and linked scalar loops with deferred flags, integer and NEON lowering. The example returns 1511775106 (shell status 130), 10 translated instructions |
| `723a0136` | M2, relocated math64.dll and dynamic late64.dll, ordinal and named imports, nested callbacks, six arguments, TEB last error and WriteFile. 320 translated instructions and 21 services, matching CPU state and output |
| `3f353e92` | M3, threads, FLS, TLS, SEH unwind and guard faults, Unicode file I/O, original FX jit_smc body. 56,234 translated instructions, 2,007 invalidations and zero fallback under both signatures |
| `610fd332`, `646b3789`, `e373725a`, `dd8d514a`, `30d9f3f7` | M4, child processes and inherited pipes with full 0xbadc0ffe exit, virtual HKCU and environment isolation, 7-Zip archive round trips and OLE string copies |
| `8e4f9e2a`, `06bce1ea`, `ffd41a91`, `633485c3` | M5 owned Win32 programs, hidden nonactivating AppKit panels, CoreGraphics, CoreText, callbacks, message queues, resources, Unicode text edit, save and reopen |
| `c34c948e` | Owned x64 installer extracts a resource, registers under HKCU, launches the editor twice and uninstalls without deleting the user's document. A real i386 PE32 bootstrapper reports unsupported WoW64 before entry |
| `81d59475`, `0262b8e` | Native Metal readback through D3D11 COM vtables. A limited Shader Model 4 translator renders two offscreen draws, 768 covered samples across 6,144 pixels and 24,576 bytes checked, 108,616 translated instructions and zero fallback |
| `8471add`, `942edd4` | Checked bitmap decoding, guest image lists and group icons, offscreen cursor state |
| `557ccf9`, `f06dac5` | FMA3 cancellation at ±2^-54, float conversions, YMM upper state and SSSE3/AVX2 horizontal arithmetic checks |
| `b3a24abc`, `108089d` | Four paired compute kernels, linked integer NEON loops and 48 scalar/vector loop variants |
| `0b9623ce`, `3509c19a` | Persistent A64 block cache and seeded JIT differential including packed string operations |
| `d426d2d0`, `16498372`, `ff06ee3a`, `89280536`, `cbdcca3c` | Common-control subclass chains, toolbars, tabs, timers, scroll ranges, offscreen themes and text layout |
| `e92bea1b`, `17688717`, `46309ffb`, `1d94fad9` | FX corpus file, dynamic load, DLL, callbacks, SEH, TLS and thread programs with SDK-free declarations. The C++ workloads use guest Win32 primitives in place of unavailable STL functions. Includes reentrant APCs, waits, timer queues and thread pools |
| `b44ca1f3`, `d8a55998`, `fc0cc7a3` | Private clipboard, COM apartment state and nested drop-target AddRef and Release, retryable InitOnce |
| `231162a7`, `c2a4d3a2`, `ca02631f`, `df1cd6e8`, `ca00fc93` | x87 binary80 arithmetic, square root, comparisons and remainder reductions with rational reference tests. Masked AVX fault suppression, SSE3 and blends |
| `9817c7d4` | Bounded indexed-read loops with 4 KiB protection checks and exact budget exits |
| `75eb8867`, `6e4a45b1`, `dc550397`, `9dea3411` | Variadic strings, calendar values over a full Gregorian cycle, guest profile, offline adapter and WinSock status |
| `95553c74`, `ac938f71`, `9da684ec`, `0309a9f` | Hidden dialogs, font enumeration with CoreText, drag images and tooltips |
| `6544bc62` | Explicit Win64 unwind and context restoration through language callbacks, including target cleanup and consolidation |
| `b4ef3b29` | Typed registry queries, missing string terminators, zero on failure and expansion of private guest variables |

## Machine and capability probes

2026-12-20 baseline on macOS 27.0 (26A428), Darwin 27.0.0, native Apple M1, 4 performance and 4 efficiency cores, 16 GiB RAM, zero swap used, 42 GiB free and 16,384-byte host pages. General Rosetta was absent by path, oahd process and RosettaUpdateAuto receipt. The Linux-specific installation is separate. Track B is disabled.

Command Line Tools at `/Library/Developer/CommandLineTools` supply SDK 27.0 and Apple Clang 21.0.0. Git 2.54.0, CMake 3.29.0, Ninja 1.13.1 and Python 3.13.7 were installed. Homebrew 4.6.19 rejected this OS during a dry run. The bootstrap script verifies the official LLVM 21.1.8 macOS ARM64 archive by SHA-256 for Clang, LLD, llvm-readobj, llvm-objdump and llvm-dlltool. No Microsoft SDK, administrator access or machine-wide settings changes were needed.

Ad hoc and hardened signing with only `com.apple.security.cs.allow-jit` both executed generated ARM64 code using pthread JIT write protection and instruction-cache invalidation. The alternate signal stack observed SIGBUS (10/1) for an RX JIT write, PROT_NONE guard and protected SMC write, SIGSEGV (11/2) for an unmapped read, and SIGILL (4/2) for UDF. The VM keeps guest bytes non-executable on the host. Software checks enforce independent 4 KiB permissions even across subpage boundaries.

Run `sh tests/win64/host/compat_probe.sh build-darwin` on SDK 27. Both signing modes reported the two cross-architecture entitlements absent. The x86_64 support query returned 1. Setting the 4 KiB spawn attribute returned 0 followed by spawn error 88 (EBADMACHO). The x86 VA layout variant also failed with 88. Mapping at 0x7ffe0000 returned Mach error 1, TSO via thread_set_x86_64_compat(1) returned 5, and the x18 switch enabled and restored in an isolated child. The runner uses none of those extensions.

## Paired performance

```sh
python3 -B tests/win64/bench/check.py build-darwin/win64_bench build-darwin/fixtures
build-darwin/win64_bench build-darwin/fixtures/suite.exe jit vector
```

Use a quiet machine. LLVM 21.1.8 -O2 compiled each source twice. The register kernel performs 262,144 rounds. The other three perform 131,072 each. Python independently derives all four checksums. Nine warm pairs alternate AB and BA after a cold first call, excluding PE load. Percent is the median of 100 × native / translated. Totals include cold execution. Peak RSS includes the benchmark harness.

| Work | Mode | ARM64 µs | Guest cold µs | Guest warm µs | Native % (min–max) | JIT instructions | Interpreted | Fallback | Peak RSS bytes |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| register | jit | 526.417 | 573.167 | 544.500 | 96.694 (96.164–100.291) | 20971570 | 0 | 0 | 1900544 |
| register | interp | 491.083 | 134753.625 | 130730.625 | 0.378 (0.365–0.398) | 0 | 20971570 | 0 | 1818624 |
| indexed | jit | 338.708 | 397.958 | 339.750 | 99.706 (98.331–99.763) | 17039540 | 0 | 0 | 1933312 |
| indexed | interp | 327.459 | 127950.583 | 124516.500 | 0.265 (0.262–0.279) | 0 | 17039540 | 0 | 1835008 |
| calls | jit | 472.125 | 28564.208 | 26610.541 | 1.775 (1.726–1.829) | 16384480 | 0 | 0 | 1949696 |
| calls | interp | 474.209 | 106317.041 | 107151.458 | 0.449 (0.397–0.460) | 0 | 16384480 | 0 | 1835008 |
| vector | jit | 529.375 | 629.750 | 533.167 | 99.817 (94.565–100.860) | 14418200 | 0 | 0 | 1949696 |
| vector | interp | 490.959 | 129099.417 | 126894.292 | 0.387 (0.368–0.389) | 0 | 14418200 | 0 | 1867776 |

These are isolated microbenchmarks on this M1. They exclude loading and application I/O. All builds and tests were paused during measurement. Each experiment used identical native and PE objects in baseline, candidate, candidate, baseline order.

* Scalar link medians were 3.149%, 96.583%, 96.689%, 3.818%. Dispatches fell from 2,621,460 to 670. A noisy unisolated 49–150% run was excluded.
* Vector link medians were 7.465%, 99.812%, 98.929%, 11.187%. Dispatches fell from 1,310,780 to 390. Every run retired 14,418,200 guest instructions. Unrelated register and memory timing fluctuations are inconclusive.
* Indexed load medians were 5.062%, 99.644%, 99.475%, 3.613%. Combining adjacent compatible register operations separately measured 79.996%, 99.644%, 99.475%, 79.583%. The final full run used 320 bounded reads and no misses. Conditional calls still required 5,898,620 dispatcher entries.

## Current blockers and next steps

1. [Portable Notepad++ 8.9.9.1](https://github.com/notepad-plus-plus/notepad-plus-plus/releases/tag/v8.9.9.1) reported a missing icon through `user32!MessageBoxW` at guest return address `0x140021926` after two loads of resource 501 failed. The probe at `b4ef3b29` created six offscreen windows with 209 callbacks, 39,910,494 JIT instructions, zero fallback and no guest exceptions. Complete resource support, then use an explicit guest input script to open, edit, save and reopen the owned file.
2. [Windows x64 Node v24.24.0](https://nodejs.org/download/release/v24.24.0/SHASUMS256.txt) enters its runtime and requires additional dynamic ntdll file and system queries starting with `RtlNtStatusToDosError`. Test the CLI version, then real V8 evaluation and code invalidation. The guest is offline. WinVerifyTrust reports TRUST_E_PROVIDER_UNKNOWN when no provider is available.
3. Link eligible branches and leaf calls with checked return slots. Preserve registers, flags, precise faults and instruction budgets. The current isolated performance numbers do not establish throughput for complete applications. Full Windows API and instruction coverage, general installer compatibility, games, Chrome, Electron and .NET remain open.

```sh
./scripts/win64/fetch-notepad.sh
python3 -B scripts/win64/probe-notepad.py build-darwin/transmute-win64 --engine jit --tail 8
./scripts/win64/fetch-node.sh
mkdir -p build-darwin/node-prefix
build-darwin/transmute-win64 --engine jit --stats --prefix build-darwin/node-prefix artifacts/win64/node/node.exe --version
```

These last two probes diagnose incomplete applications. A runner error reports status 125, a null guest exit code, the stopped PC and the failed service. They are separate from the passing CTest workloads.
