# Transmute for Apple Silicon

Work on `feat/macos-win64-runtime` in `~/Developer/transmute` started at upstream `00745dbc881526e921e6771143c6ae0dfd6969ad`. All commits are local. The opt-in target has its own Darwin VM, PE loader, Win64 ABI, x64 interpreter, ARM64 translator and native services. No host x64 execution is required. This is a compatibility prototype for known test inputs. Use only trusted programs and disposable prefixes.

**Latest clean Release gate** at `0262b8e` passed 53, failed 0, skipped 0, including the official portable x64 7-Zip test. `6739a62b` and `c8b320a3` also passed the targeted shader and service regressions. Commands run from the repository root follow.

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
| `0b9623ce`, `3509c19a` | Persistent A64 block cache and seeded JIT differential including packed string operations |

## Machine and capability probes

2026-12-20 baseline on macOS 27.0 (26A428), Darwin 27.0.0, native Apple M1, 4 performance and 4 efficiency cores, 16 GiB RAM, zero swap used, 42 GiB free and 16,384-byte host pages. General Rosetta was absent by path, oahd process and RosettaUpdateAuto receipt. The Linux-specific installation is separate. Track B is disabled.

Command Line Tools at `/Library/Developer/CommandLineTools` supply SDK 27.0 and Apple Clang 21.0.0. Git 2.54.0, CMake 3.29.0, Ninja 1.13.1 and Python 3.13.7 were installed. Homebrew 4.6.19 rejected this OS during a dry run. The bootstrap script verifies the official LLVM 21.1.8 macOS ARM64 archive by SHA-256 for Clang, LLD, llvm-readobj, llvm-objdump and llvm-dlltool. No Microsoft SDK, administrator access or machine-wide settings changes were needed.

Ad hoc and hardened signing with only `com.apple.security.cs.allow-jit` both executed generated ARM64 code using pthread JIT write protection and instruction-cache invalidation. The alternate signal stack observed SIGBUS (10/1) for an RX JIT write, PROT_NONE guard and protected SMC write, SIGSEGV (11/2) for an unmapped read, and SIGILL (4/2) for UDF. The VM keeps guest bytes non-executable on the host. Software checks enforce independent 4 KiB permissions even across subpage boundaries.

Run `sh tests/win64/host/compat_probe.sh build-darwin` on SDK 27. Both signing modes reported the two cross-architecture entitlements absent. The x86_64 support query returned 1. Setting the 4 KiB spawn attribute returned 0 followed by spawn error 88 (EBADMACHO). The x86 VA layout variant also failed with 88. Mapping at 0x7ffe0000 returned Mach error 1, TSO via thread_set_x86_64_compat(1) returned 5, and the x18 switch enabled and restored in an isolated child. The runner uses none of those extensions.

## Paired performance

```sh
build-darwin/win64_bench build-darwin/fixtures/kernel.exe jit
build-darwin/win64_bench build-darwin/fixtures/kernel.exe interp
```

Use a quiet machine. LLVM 21.1.8 -O2 compiled the same source twice. Each call performs 262,144 dependent rounds to 0xbe5145d0. Nine paired warm calls alternate AB and BA after a cold first call, excluding PE load. Percent is the median of 100 × native / translated. Totals include cold execution. Peak RSS includes the benchmark harness.

| Register loop | ARM64 median µs | Guest cold µs | Guest median µs | Native % (min–max) | JIT instructions | Interpreted | Fallback | Peak RSS bytes |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Initial JIT | 493.500 | 36071.125 | 16204.291 | 3.050 (2.718–3.580) | 20971570 | 0 | 0 | 1769472 |
| Linked JIT | 527.083 | 628.291 | 545.500 | 96.689 (91.773–100.268) | 20971570 | 0 | 0 | 1802240 |
| Interpreter | 494.042 | 125871.709 | 123804.042 | 0.399 (0.394–0.425) | 0 | 20971570 | 0 | 1769472 |

With all workers paused the baseline, candidate, candidate, baseline comparison gave 3.149%, 96.583%, 96.689%, 3.818%. Dispatches fell from 2,621,460 to 670. A noisy unisolated 49–150% run was excluded. This narrow result covers scalar loops without memory accesses. It does not measure application throughput.

## Current blockers and next steps

1. [Portable Notepad++ 8.9.9.1](https://github.com/notepad-plus-plus/notepad-plus-plus/releases/tag/v8.9.9.1) reaches `user32!LoadIconW` at guest return address `0x140106e22` after settings initialization. Extend icon, bitmap and common control support. The guest has no network interface or trust provider. WinVerifyTrust reports TRUST_E_PROVIDER_UNKNOWN.
2. Broaden paired measurements to indexed loads, direct calls and vector loops. Continue differential ISA tests, including precise exceptions, before accepting optimizations.
3. Exercise more original FX corpus programs and real application behavior. The owned installer, limited graphics layer and guest JIT tests do not establish compatibility with general installers, games, Chrome, Electron or .NET.
