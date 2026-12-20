# Transmute for Apple Silicon

Work on `feat/macos-win64-runtime` in `~/Developer/transmute` started at upstream `00745dbc881526e921e6771143c6ae0dfd6969ad`. All commits are local. The opt-in target has its own Darwin VM, PE loader, Win64 ABI, x64 interpreter, ARM64 translator and native services. No host x64 execution is required. This is a compatibility prototype for known test inputs. Use only trusted programs and disposable prefixes.

**Latest clean Release gate** at `cee647ea` passed 226, failed 0, skipped 0 in 358.37 s. It includes Windows ripgrep, Notepad++ editing, 7-Zip install, archive navigation and removal, SQLite WAL, Node JavaScript, WebAssembly, shared-memory workers, child process pipes and an offscreen OpenGL context test. Both guest engines were exercised. This gate includes the deployment, floating-point, console, signal, file dialog and embedded Python suites. Later commits have separate checks listed below. The SDK 15.2 build ran 155 tests with 20 optional skips before the separate application pass covered all skipped cases and the real CLI. Run these commands from the repository root.

```sh
cd ~/Developer/transmute
arch -arm64 /bin/zsh
./scripts/win64/bootstrap-llvm.sh
./scripts/win64/fetch-7zip.sh
./scripts/win64/fetch-7zip-setup.sh
./scripts/win64/fetch-sqlite.sh
./scripts/win64/fetch-ripgrep.sh
./scripts/win64/fetch-notepad.sh
./scripts/win64/fetch-node.sh
./scripts/win64/fetch-python353.sh
cmake -S . -B build-darwin -G Ninja -DCMAKE_BUILD_TYPE=Release -DTRANSMUTE_DARWIN_WIN64=ON
cmake --build build-darwin -j4
ctest --test-dir build-darwin --output-on-failure
git log --oneline 00745dbc..HEAD
```

Choose a new build directory for a fresh test. The 7-Zip test registers only if the pinned binary is present at configure time. The installer, archive viewer, ripgrep, SQLite, Notepad++, Node and CPython tests skip when the corresponding executable is absent. The runner alone builds without LLVM cross tools with `-DBUILD_TESTING=OFF`. Python generates compact UTF-16 classification tables at build time (Unicode 15.1 here, 96 combinations in 72 pages). The runner has no Python dependency. Build output, tool packages, prefixes, archives and all third-party executables stay under ignored paths.

## Measuring compatibility

`--inspect-imports` reads a single AMD64 PE from disk. It shares the runner's import resolver, including DLL ownership, aliases, data exports and ordinals. It never creates a prefix or calls any guest code. The optional report groups missing native exports by the number of images importing them.

```sh
build-darwin/transmute-win64 --inspect-imports artifacts/win64/node/node.exe
python3 -B scripts/win64/import-coverage.py build-darwin/transmute-win64 \
  artifacts/win64/node/node.exe artifacts/win64/notepad/notepad++.exe \
  artifacts/win64/7zip/x64/7za.exe artifacts/win64/7zip/7z2606-x64.exe \
  artifacts/win64/sqlite/sqlite3.exe
```

At `c705b116`, the five images above imported 415, 633, 145, 76 and 147 slots respectively. The number of missing native bindings was 143, 85, 6, 3 and 10. A separate local survey that also included selected 7-Zip, Blender, Python, TBB and multimedia images found 1,203 distinct missing native exports across 29 files. `UnhandledExceptionFilter` was imported by 22. At `14bac149` the same 29-file set had 1,039 missing native exports and 49 separate external DLL names. The first five images had 124, 80, 5, 2 and 4 unbound native slots respectively. At `06cd15bb` the same group had 968 distinct missing native exports, 49 external DLL names and 115, 76, 1, 2 and 3 unbound slots in the five applications. This sample is biased toward desktop and media workloads. External DLL names are reported separately because the application may supply them. Delay imports may never execute. Neither import counts nor a single successful launch measure full compatibility. The execution tests below exercise specific behavior.

## Optional guest window presentation

The default is offscreen. The following manual command opts in to a non-activating NSPanel with a Windows x64 text field, button and color swatch. Leave off `--show-window` for automated runs and use `ctest --test-dir build-darwin -R 'win64_(m5_viewer|presentation_tests)' -V`. No visible panel was ordered during engineering. Native onscreen presentation still needs manual verification.

```sh
mkdir -p build-darwin/viewer-prefix build-darwin/viewer-home
HOME="$PWD/build-darwin/viewer-home" CFFIXED_USER_HOME="$PWD/build-darwin/viewer-home" \
  build-darwin/transmute-win64 --engine jit --stats --arg 0 --show-window \
  --prefix "$PWD/build-darwin/viewer-prefix" build-darwin/fixtures/viewer.exe
```

An independent capture test checked all 120 pixels of a clipped hierarchy, input routing, stale events and close. The scripted viewer ran three guest windows, seven paints and 21 callbacks in each engine with zero fallback. The local `build-darwin/viewer-demo` copy pins the working runner and owned PE from `8911df43`.

## Real x64 workloads

```sh
python3 -B scripts/win64/probe-notepad.py build-darwin/transmute-win64 --engine jit --exercise
python3 -B scripts/win64/probe-notepad.py build-darwin/transmute-win64 --engine interp --exercise
python3 tests/win64/real_cli.py build-darwin/transmute-win64 artifacts/win64/7zip/x64/7za.exe build-darwin
python3 -B tests/win64/corpus/node.py build-darwin/transmute-win64 version --engine jit
python3 -B tests/win64/corpus/node.py build-darwin/transmute-win64 eval --engine jit
python3 -B tests/win64/corpus/node.py build-darwin/transmute-win64 v8 --engine jit
python3 -B tests/win64/corpus/node.py build-darwin/transmute-win64 wasm --engine jit
python3 -B tests/win64/corpus/ripgrep.py build-darwin/transmute-win64 --engine jit
python3 -B tests/win64/gui/file_manager.py build-darwin/transmute-win64 artifacts/win64/7zip/7z2606-x64.exe --engine jit
python3 -B tests/win64/corpus/node_files.py build-darwin/transmute-win64 --engine jit
python3 -B tests/win64/corpus/node_files.py build-darwin/transmute-win64 --engine jit --watch
python3 -B tests/win64/corpus/node_workers.py build-darwin/transmute-win64 --engine jit
python3 -B tests/win64/corpus/node_spawn.py build-darwin/transmute-win64 --engine jit
ctest --test-dir build-darwin -V -R 'win64_m6_7zip_setup|win64_m4_sqlite|win64_python_'
```

The [Windows x64 ripgrep 16.0.0 release](https://github.com/BurntSushi/ripgrep/releases/tag/16.0.0) searched 24 files in Unicode directories with four workers. Python verified all 72 submatches, byte spans, line numbers and paths. A positive glob includes one otherwise ignored match. A no-match run returns 1. Mapped and streaming reads find captures across a 16 KiB boundary. The clean gate logged 3,196,913 JIT instructions for the parallel search and 25,833,629 for the mapped search with no fallback.

Windows `7zFM.exe` and `7z.dll` opened independently generated ZIPs in an isolated prefix. The guest navigated into a folder, read its three Unicode rows and returned to the root. Both engines executed 752,059 guest instructions on this path with 11 logical windows and 23 paints. Incorrect and missing labels fail the test. The windows remain offscreen.

At `31ad612d`, Windows Node `fs.watch` tracked a Unicode rename across a change of recursive scope. A checked JIT run executed 89,718,666 instructions, including 2,148,220 in guest-generated code, and fell back zero times. Directory changes use coalesced Darwin vnode notifications and bounded snapshots. Up to 4,096 live descriptors and 65,536 entries are tracked per scan. A create followed immediately by a delete may disappear between scans. Pure access-time changes may generate no vnode event.

[CPython 3.5.3](https://www.python.org/ftp/python/3.5.3/) runs as an unmodified Windows x64 DLL inside an owned x64 embedding application. The fetch script verifies a specific open-source member from the [Windows Blender 2.79b package](https://download.blender.org/release/Blender2.79/) using the pinned directory, compressed bytes, uncompressed SHA-256 and CRC. It downloads only those ranges and verifies the separate PSF source archive in full. Each disposable prefix gets a checked selection of 615 matching pure Python files. No system DLLs or user Python paths are used. At `276082ac` initialization, Python arithmetic, marshal I/O, Unicode file creation, finalization and DLL detach completed in both engines. The check compares the exact bytes `7f 85 32 51` and `Python 707264\r\n`, stdout and an exit code of zero. It rejects exceptions, .pyc writes and fallback. The JIT ran 275,435,638 instructions and 233,846 services in 8.12 s. The interpreter ran 275,151,468 instructions in 26.68 s. These individual integration timings include initialization.

[Official portable x64 Notepad++ 8.9.9.1](https://github.com/notepad-plus-plus/notepad-plus-plus/releases/tag/v8.9.9.1) opens, edits, saves, exits, reopens and edits the same document again. The test verifies the executable (SHA-256 `5518ad65f576b993c48da1878bda83a62f7a101d246aefab472379ca8800390c`) and four XML resources. It uses no plugins or updater. A disposable prefix receives `Guest file` with CRLF exactly once. Each launch sends characters to the guest Scintilla control and invokes Notepad++ Save and Exit via its own message queue. No host files are edited outside the test directory.

| Launch at `11118f0f` | Exit | JIT instructions | Interpreted on JIT run | Fallback | Guest windows / paints | Saved SHA-256 in both engines |
|---|---:|---:|---:|---:|---:|---|
| First edit | 0 | 50,085,430 | 0 | 0 | 41 / 15 | `6c97f5a7ca7dc52684480b6944c836d3481860f94a4782bea0b0d3f58a879ff2` |
| Reopen and prepend Again | 0 | 30,877,766 | 0 | 0 | 41 / 15 | `5718e69caf8d76ad78e9976b490e5eacc2b651291aea1ec580754966cc3b02ea` |

The final bytes are `Again First Guest file\r\n`. Both launches consumed all eight events and observed zero guest exceptions. A separate `--cache` run reused 50,436 translations on reopen with the same hashes. Callback and instruction totals can vary with timer scheduling. The tests check exact output and complete execution by the selected engine.

[Official 7-Zip Extra 26.06](https://github.com/ip7z/7zip/releases/tag/26.06) x64 `7za.exe` has SHA-256 `dd3757f31c97e33776f2590317d4fb12f2da075db3dbb1e3f94d0f2a01d84ffa`. Both engines extract a Deflate ZIP into an empty prefix and verify SHA-256 for 6,896 bytes across three files including a nested Unicode name and an empty file. Both create ZIP and multi-file 7z archives, read independently with Python and macOS tar. A measured extraction exited 0 after 377,033 JIT instructions and 4,265 native calls with zero interpreter instructions or fallback. ZIP creation ran 646,912 translated instructions and 7z creation ran 1,266,004. The optional `--cache` reduced fresh translations on the archive test from 8,456 to 16, restoring 8,440 authenticated code blocks. Tests cover a changed image, damaged cache and key rotation. Only eligible read-only image blocks persist. Guest-generated code is always revalidated in memory.

The [official 7-Zip 26.06 x64 installer](https://github.com/ip7z/7zip/releases/tag/26.06) has SHA-256 `9b697f65ecc2d9b0152f5ee96d72dde522a7827690349d9307935dacf40f42ec`. Both engines installed 107 files (5,899,436 bytes). The tests hash each path and file against an independent macOS tar extraction. A fresh Windows process checks the virtual registration. Two more run the installed `7z.exe` and `7z.dll` to test and extract an owned ZIP. The uninstaller starts a second guest process. `--wait-children` verifies its exit, engine and fallback counts even after the guest parent closes both handles. The application directory and uninstall registration disappear. User data remains intact. The installer queues its running helper and temporary directory for removal. `transmute-win64 --prefix DIR --prefix-reboot` replays only the guest registry queue. Both engines verified two removals, a second empty replay and preservation of the archive and document. It never requests a host reboot.

| Installer test at `4304606f` | Interpreter ms | ARM64 JIT ms | JIT instructions | Fallback |
|---|---:|---:|---:|---:|
| Setup | 40,512.13 | 4,693.58 | 496,551,433 | 0 |
| Test archive | 85.53 | 50.18 | 795,753 | 0 |
| Extract | 81.97 | 52.16 | 811,406 | 0 |
| Uninstall and wait for helper | 62.32 | 67.52 | 1,747 parent and 19,176 child | 0 |

These are single process-launch timings from CTest. Both engines produced the SHA-256 `51657fd57ed223a7fb943d5e7b6cb014f2526b2632e5cdf3ee39e9610dfbfdc8` for the 18,200-byte extracted file.

[Official Node v24.24.0](https://nodejs.org/download/release/v24.24.0/SHASUMS256.txt) for Windows x64 has SHA-256 `48d1892809ac34d21aed7b21b3fbf6d6a4273b34a6637215e02f2d8fcefcb38e`. The two compute tests use a dynamically constructed JavaScript function and a small WebAssembly module. Python independently calculates the answer for 50,000 iterations. All four scenarios passed in both engines. Each ARM64 JIT run exited 0 with zero interpreted instructions and zero fallback. Counts for concurrent workloads vary.

In the `e2739b5b` clean run two Windows Node V8 isolates exchanged a SharedArrayBuffer. Exactly one waiter woke. Both engines produced `win32 x64 ok 1 0 1268639352 305383032 32768 73`. The interpreter ran 268,194,003 instructions in 40.55 s. The JIT ran 260,760,409 in 10.35 s including 18,995,100 from guest-generated code, six workers, 40 callbacks, 29 generation retries and zero fallback or guest exceptions. Scheduling changes the instruction count between runs.

| Node at `fa3af03` | Output | JIT instructions | From generated x64 code | Workers | Translation retries |
|---|---|---:|---:|---:|---:|
| version | `v24.24.0` | 2,030,840 | 0 | 0 | 0 |
| eval | `42` | 82,539,769 | 1,579,532 | 5 | 0 |
| v8 | `win32 x64 3380997205` | 111,099,569 | 11,340,987 | 5 | 10 |
| wasm | `win32 x64 3380997205` | 105,588,929 | 12,822,952 | 5 | 0 |

An earlier V8 run produced the correct output with one unwanted interpreter step. The regression changes guest code during translation. The JIT checks the page generation again after publishing and retries stale translations. Retries are bounded and reported separately.

The Windows Node child-process test checks Unicode arguments, the working directory, distinct environment variables, three redirected streams and a full 32-bit child exit code of `0x12345678`. At `c705b116` the parent returned 0 after 101,454,660 JIT instructions, 3,093,827 of them from generated guest code. The child ran another 95,127,813. Both reported zero fallback, interpreted instructions and exceptions. Elapsed time was 4,789.94 ms on the JIT and 24,031.25 ms in the interpreter. These are individual integration test timings.

The separate Node file application runs from a Unicode path, writes 39 UTF-8 bytes, verifies size, renames, and reads synchronously and asynchronously. At `4304606f` it retired 94,560,385 JIT instructions, 2,189,420 of those from guest-generated code, with nine workers, 44 callbacks and zero fallback.

[SQLite 3.55.0 Windows x64](https://www.sqlite.org/download.html) at `23d2232e` writes and reopens a Unicode-named database. The test checks rollback on a duplicate key and reads committed data from a second process while a third writer encounters a lock. Native SQLite independently checks integrity and every row, appends one record, and the Windows shell sees all 1,026 records. The incremental JIT run retired 27,783,527 instructions across the workload with zero fallback. Timings and instruction totals vary with the two-process rendezvous.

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
| `8c127d03`, `f45609a4`, `a9b4c0f5`, `4fa5becb`, `2fd25b3a`, `fe6bbc28` | BMI, pair atomics, SSE2 feature reporting, masked and streaming operations, x87 save and restore, NEON packed dot products |
| `c8aaf3b3`, `50349827`, `f6d37fa9`, `64065972`, `16b2fe2d` | NT queries, Windows Node version, I/O completion ports, guest event provider registration and duplicated handles |
| `ca0e0b21`, `c3487517`, `87df5ca4`, `03e4e489`, `7dd0367` | PNG icons, private input scripts, thread hooks, explicit guest modal choices and GDI clipping regions |
| `8043312c`, `7dc7144a`, `5c86e1e9` | Unicode character properties, code page metadata, casing and comparison |
| `73003f30`, `e9db4a11` | Conditional paths and direct leaf calls with guarded stack slots, dynamic x64 unwind tables |
| `eb1a7f51`, `ffb6e9b3` | Per-page guest call-target metadata. The 104-test incremental gate passed in 36.35 s. Both signatures ran the original FX self-modification program with 19,428 guest-generated instructions in 2,016 translations and 2,007 invalidations |
| `1fc3b34a`, `60a04b62`, `50207968` | Application restart settings scoped to the guest, premultiplied GDI alpha blending, menu nesting limits, locked paints and Win32 send timeouts |
| `61992a2d`, `e53bbc16` | Two worker threads exit from a self-unloading guest DLL, plus redirected pipe aliases and standard stream duplication |
| `b72b00d6`, `03f0ba0e`, `7c10715d`, `bffa84cb` | Floating results in XMM0, registry shell associations, guest CPU topology, MMX aliasing and packed arithmetic |
| `1b997f3b`, `8408a8f`, `f7a0359`, `11118f0f` | Clipped rectangle frames, private input composition, byte pipe state and M5 Notepad++ CLI regression |
| `fa2225cc`, `fa3af03` | Atomic page discard and decommit, retry of stale translations, Windows Node JavaScript and WebAssembly |
| `e80cd85`, `6dd4c004`, `bc0f6108`, `d3facfed`, `43cf9fd0`, `df858427` | CRC32C, XSAVE/XRSTOR, reserved VEX fields, AVX, resumable VSIB gathers and AVX2. Guest CPUID and IsProcessorFeaturePresent share the profile |
| `3508a93e`, `f45711c7`, `d5efd3d4`, `9e81dd62` | CoreText DirectWrite layout, Direct2D bitmap targets, geometry and text, four offscreen DXGI presents with 712 Metal readback bytes |
| `34ef8cf4`, `47a547a8`, `def249f0` | Node filesystem I/O, final paths after rename, per-DLL service lookup and negative static imports |
| `13e21606`, `47b05c5b`, `cdf8d9b` | Cross-process section views and OFD byte locks. A guest child patches executable code to return 91 and a remapped alias updates it again to return 7. The JIT executed 192 generated instructions with two invalidations |
| `b4787d86`, `22221727`, `31beee5c`, `8eed0b2b`, `5b1155c5`, `4304606f` | CRT command-line globals, nested image paths, DLL exit tables, binary BSTR ordinals, child supervision and the x64 installer |
| `23d2232e` | SQLite WAL, rollback, Unicode database, concurrency and two-way host compatibility |
| `a40aaceb`, `9a30621d`, `1eb8de62` | Delay import policy, virtual account and shell item lists |
| `93728fcc`, `685d88e9`, `ce78f503` | Cross-process mapped atomics, 4 KiB copy-on-write, APFS lock creation, explicit prefix cleanup |
| `4bd9b0b0`, `c98c64a0`, `b227e0f5`, `c5c346b8` | Indexed textured quads, scissor and alpha composition, dynamic buffers, D32 depth, culling and exact Metal readbacks |
| `688ac71b`, `1d72afcb`, `d9d2d3f2`, `a72fbda8`, `89b9aca7` | SIMD and x87 exceptions, memory alignment, REP fault restart and independent vector byte searches |
| `09753c77`, `e2739b5b`, `9b2863d8`, `d33a837c`, `f2ffcdf9` | V8 isolates, versioned CRT, floating-point service arguments, DLL startup, page-bounded strings and standard streams |
| `8911df43` | Interactive viewer and opt-in AppKit presentation |
| `ce16268f`, `e585a9d0`, `d537253a`, `8e716af3` | GLU transforms, private assembly manifests, ANSI paths, Node child process and IOCP pipe verification |
| `6c557b2f`, `ce32ac12`, `e7a3d7f8` | Thread CPU time, security descriptor layouts, MSVC RTTI storage and scoped cleanup |
| `28353e81`, `7930f0a8`, `9c0b8b44`, `ba37f327` | F16C, fused multiply-add exception priority, CPUID gates for MOVBE, BMI1/2, ADX and FMA3 |
| `4a10066c`, `9409ca8f`, `c705b116` | Wide CRT streams and file descriptors, fixed-function WGL and import coverage. Hidden CGL drew 9,216 checked pixels with 261,179 x64 instructions and 3,217 services per engine |
| `55135532`, `0efaf116`, `0decfaee`, `ebb784b5` | Interruptible pipes, mixed waits, MSVCP mutexes and conditions, x87 CONTEXT and redirected standard streams |
| `34243a7d` | Read-only datafile and image resource handles for PE32 and PE32+, including no DLL initialization, no executable permission and in-process share checks. 45 targeted passes |
| `bfba2384`, `38f469da`, `a6449d2b` | INT 29h, last-chance exception filters and rollback after failed DLL initialization. Eight load and unload cases, including 516 repeated TLS loads, and 14 fully instrumented sanitizer passes |
| `8805a108`, `09b22b51` | macOS 11 deployment target, ARM64 loader checks and portable cross-process cancellation on older Apple SDKs |
| `a2df3067`, `5f71089a`, `b4c44ad2` | LLP64 integer ranges, formatted output, direct binary32 and binary64 parsing under guest rounding, and typed scalar math |
| `b60a2141`, `245b3d5e`, `4155f4ff` | Four-process ID and handle test, guest ordering, stack frames and per-thread virtual processor identity. Nine workers verified RDTSCP, RDPID and Win32 |
| `69c04d0f`, `043f5807`, `34080207`, `276082ac` | CRT error tables, guest signal handlers and abort, character classification and C or UTF-8 locales. CPython passed both engines |
| `6a5de2bb`, `9b28d2a2`, `14bac149` | Button state, Open and Save dialogs, an isolated 80×25 text console, file types and shell images. File selection used 332 scripted events and checked 12,552 guest instructions per engine |
| `5c2a23c1` | Win64 setjmp, longjmp and STATUS_LONGJUMP. Five successful paths, including unwind from a callback, plus a malformed buffer that must fail before cleanup. All 46 selected tests passed |
| `b71ad4a8` | Host FPCR and FPSR isolation. The independent conversion check caught 304 discrepancies in 52,000 cases at the normal boundary. Two larger 104,000-case seeds passed after correction |
| `ce26e55e`, `044678b6`, `4a6acd32` | IEEE underflow behavior, 230 SSE and AVX arithmetic forms with exact reference answers, x87 FXTRACT and FSCALE across all exponents, and 18-digit packed decimal round trips |
| `9e836c37`, `be7f0954`, `d2f5837c` | MSVC FH3 metadata emitted by Clang, typed catches, copies, inheritance, rethrows and destructor order. Nested SEH crossed two native callbacks and left both initialization objects reusable. A separate EXE and rebased DLL completed three C++ exceptions in 591 JIT instructions without fallback |
| `796335f2`, `8b561b65` | UTC conversion and calendar formatting over 376,565 days, per-thread buffers and registered class lifetimes across threads |
| `1d825ac8`, `b06210da` | Cross-process registry enumeration, Unicode lengths, last-write times and old prefix migration. Real Windows CPython reads and writes named and default registry values in the disposable prefix |
| `aa87593e` | Eight process-exit paths including a spinning main thread, blocked waits, nested callbacks, _exit and TerminateProcess. Full DWORD codes, caller TLS and detach order passed 512 repeated launches across both engines and 61 targeted tests |
| `90ad9bf6`, `2534994d`, `776d1cdf` | Per-thread multibyte conversions, Unicode scalar enumeration, guest ProcessPrng and virtual identity |
| `7f3e290b`, `eb7ddac9`, `4c1d332b`, `95fe94cd`, `cee647ea` | ListView and header notifications, rebars, combo boxes, accelerator tables and keyboard navigation. Sparse selection checks cover 100 million virtual items |
| `bf5e8cbb`, `4f2d22f1`, `7e324555` | Independent FS/GS selectors, write fault classification for read-modify-write instructions and descriptor privilege checks |
| `a8008f81`, `980fe40b`, `8d25eb7b` | C++ exception ownership and termination handlers, stack guarantee and guard recovery, waitable timers with issuer APCs |
| `26c0b156`, `f9c95870`, `69d15575`, `fc034ffa`, `12827ae6` | Registry notifications, shared file metadata and position, NT transfers, delete/rename lifetimes and [duplicated file and section handles](https://learn.microsoft.com/en-us/windows/win32/api/handleapi/nf-handleapi-duplicatehandle) |
| `614ef78f`, `741b22b5`, `06cd15bb` | x87 logarithms, exponentials and trigonometry. Independent Decimal checks. Decoding classified all 2,048 D8–DF ModR/M combinations, including 188 reserved forms. CPUID advertises FPU. The activation gate passed 36 tests |
| `31ad612d`, `87a48ccc` | File watches with waits, cancellation, APCs and IOCP passed 58 checks. [Native handle closure](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-zwclose) preserves last error across object families. Its 57 tests passed |

The optional `--events FILE` sends a UTF-8 script to guest windows only. Each line names `main`, `focus` or `class=Edit` and an operation such as `text A`, `keydown 0x41`, `keyup 0x41`, `char 0x3a9`, `command 0x501` or `close`. `class=SysListView32 expect-row 0 Ω.txt` checks guest row zero. A response such as `class=#32770 command 7` must match an offered dialog button. Leftover events fail the run. `win64_m5_scripted` verifies the saved UTF-16LE bytes `41 00 a9 03`. This uses no host keyboard events or Accessibility permission.

## Machine and capability probes

2026-12-20 baseline on macOS 27.0 (26A428), Darwin 27.0.0, native Apple M1, 4 performance and 4 efficiency cores, 16 GiB RAM, zero swap used, 42 GiB free and 16,384-byte host pages. General Rosetta was absent by path, oahd process and RosettaUpdateAuto receipt. The Linux-specific installation is separate. Track B is disabled.

Command Line Tools at `/Library/Developer/CommandLineTools` supply SDK 27.0 and Apple Clang 21.0.0. Git 2.54.0, CMake 3.29.0, Ninja 1.13.1 and Python 3.13.7 were installed. Homebrew 4.6.19 rejected this OS during a dry run. The bootstrap script verifies the official LLVM 21.1.8 macOS ARM64 archive by SHA-256 for Clang, LLD, llvm-readobj, llvm-objdump and llvm-dlltool. No Microsoft SDK, administrator access or machine-wide settings changes were needed.

Ad hoc and hardened signing with only `com.apple.security.cs.allow-jit` both executed generated ARM64 code using pthread JIT write protection and instruction-cache invalidation. The alternate signal stack observed SIGBUS (10/1) for an RX JIT write, PROT_NONE guard and protected SMC write, SIGSEGV (11/2) for an unmapped read, and SIGILL (4/2) for UDF. The VM keeps guest bytes non-executable on the host. Software checks enforce independent 4 KiB permissions even across subpage boundaries.

Run `sh tests/win64/host/compat_probe.sh build-darwin` on SDK 27. Both signing modes reported the two cross-architecture entitlements absent. The x86_64 support query returned 1. Setting the 4 KiB spawn attribute returned 0 followed by spawn error 88 (EBADMACHO). The x86 VA layout variant also failed with 88. Mapping at 0x7ffe0000 returned Mach error 1, TSO via thread_set_x86_64_compat(1) returned 5, and the x18 switch enabled and restored in an isolated child. The runner uses none of those extensions.

At `09b22b51` the runner compiled with Apple Clang 21 against the installed 15.2 SDK and minimum macOS 11.0. The first run passed 155 tests, skipped 20 optional application cases and failed zero in 65.51 s. After supplying the pinned executable paths, all 22 selected checks passed in 251.37 s, including the 20 previously skipped cases. The default 27.0 SDK passed all 41 targeted portability tests. Both builds ran here on macOS 27.0. Earlier SDK compilation and validation of Mach-O load commands do not establish execution on older hardware or older systems.

```sh
sdk=/Library/Developer/CommandLineTools/SDKs/MacOSX15.2.sdk
cmake -S . -B build-sdk15 -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DTRANSMUTE_DARWIN_WIN64=ON -DCMAKE_OSX_SYSROOT="$sdk" -DCMAKE_OSX_DEPLOYMENT_TARGET=11.0
cmake --build build-sdk15 -j4
ctest --test-dir build-sdk15 --output-on-failure
```

For the sanitizer pass, instrument the entire runner and native test clients consistently. The first selection passed 14/14 in 9.17 s at `a6449d2b`. The expanded set including C++, SEH, signals and nonlocal jumps passed 21/21 in 12.45 s at `d2f5837c`.

```sh
flags="-O1 -gline-tables-only -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all"
cmake -S . -B build-sanitized -G Ninja -DCMAKE_BUILD_TYPE=Debug -DTRANSMUTE_DARWIN_WIN64=ON \
  -DCMAKE_CXX_FLAGS_DEBUG="$flags" -DCMAKE_OBJCXX_FLAGS_DEBUG="$flags"
cmake --build build-sanitized -j4
ctest --test-dir build-sanitized --output-on-failure \
  -R '^win64_(m3_(cxx_.*|jump|crt_signals|seh_callback|stl_sync|filters|jit_smc)|m2_modules|x87_context|seh_tests|loader_(linked|lifecycle|datafile)|private_assembly|threads_tests|process_tests|vm_tests|streams_tests)$'
```

## Paired performance

```sh
python3 -B tests/win64/bench/check.py build-darwin/win64_bench build-darwin/fixtures
build-darwin/win64_bench build-darwin/fixtures/suite.exe jit vector
```

Use a quiet machine. LLVM 21.1.8 -O2 compiled each source twice. The register kernel performs 262,144 rounds. The other three perform 131,072 each. Python independently derives all four checksums. Nine warm pairs alternate AB and BA after a cold first call, excluding PE load. Percent is the median of 100 × native / translated. Totals include cold execution. Peak RSS includes the benchmark harness.

| Work | Mode | ARM64 µs | Guest cold µs | Guest warm µs | Native % (min–max) | JIT instructions | Interpreted | Fallback | Peak RSS bytes |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| register | jit | 526.500 | 596.416 | 544.458 | 96.524 (94.339–96.709) | 20971570 | 0 | 0 | 1933312 |
| register | interp | 492.958 | 129873.875 | 130935.833 | 0.376 (0.361–0.383) | 0 | 20971570 | 0 | 1818624 |
| indexed | jit | 350.917 | 395.209 | 352.125 | 99.645 (99.598–99.716) | 17039540 | 0 | 0 | 1966080 |
| indexed | interp | 327.416 | 125515.625 | 125055.292 | 0.263 (0.244–0.266) | 0 | 17039540 | 0 | 1835008 |
| calls | jit | 479.625 | 564.209 | 483.042 | 99.647 (99.028–105.101) | 16384480 | 0 | 0 | 1933312 |
| calls | interp | 475.042 | 105695.750 | 104370.625 | 0.454 (0.446–0.470) | 0 | 16384480 | 0 | 1835008 |
| vector | jit | 526.459 | 642.584 | 528.042 | 99.708 (99.278–99.755) | 14418200 | 0 | 0 | 1966080 |
| vector | interp | 490.916 | 133563.750 | 128570.542 | 0.382 (0.371–0.388) | 0 | 14418200 | 0 | 1867776 |

These are isolated microbenchmarks on this M1. They exclude loading and application I/O. All builds and tests were paused during measurement. Each experiment used identical native and PE objects in baseline, candidate, candidate, baseline order.

* Scalar link medians were 3.149%, 96.583%, 96.689%, 3.818%. Dispatches fell from 2,621,460 to 670. A noisy unisolated 49–150% run was excluded.
* Vector link medians were 7.465%, 99.812%, 98.929%, 11.187%. Dispatches fell from 1,310,780 to 390. Every run retired 14,418,200 guest instructions. Unrelated register and memory timing fluctuations are inconclusive.
* Indexed load medians were 5.062%, 99.644%, 99.475%, 3.613%. Combining adjacent compatible register operations separately measured 79.996%, 99.644%, 99.475%, 79.583%. The final full run used 320 bounded reads and no misses.
* Conditional call medians were 2.574%, 100.007%, 99.353%, 1.625%. Dispatcher entries fell from 5,898,620 to 390. The final run used 320 bounded call regions, no misses and the same 16,384,480 guest instructions in both engines. Regressions check stack writes, protections, code invalidation, flags and budget exits.

The 722-form NEON FP regression measured 345.318 ms before the exception fix and 349.879 ms afterward over seven pairs. Ranges overlapped and a speculative fast path was dropped. REP string restart tests reduced emitted bytes from 480 to 464, with no speed gain distinguishable from timing noise.

A separate set of 131,071-round loops showed how much performance still depends on the instruction mix. Nine quiet alternating pairs verified all checksums with zero interpreter fallback. VADDPS and VFMADD231PS register loops ran at 1.194% and 1.799% of native. Indexed VADDPS, VFMADD231PS and VPADDD ran at 1.081%, 1.078% and 0.849%. Indexed FMA used 169.541 µs native, 15,819.833 µs cold JIT, 15,757.500 µs warm JIT and 67,665.375 µs warm interpreter. The JIT range was 1.070–1.116%, peak RSS 7,258,112 bytes. These still return to the dispatcher about once per iteration. The exploratory harness is in the ignored `build-oracle/loop-audit` directory. The four faster kernels above do not establish an overall application speed.

## Current blockers and next steps

1. Verify nested handlers and object destruction within the same C++ function. A new Clang-generated FH3 case resumed at a bogus guest PC `0x100000000` on a normal inner catch return. Compressed `vcruntime140_1.dll!__CxxFrameHandler4` metadata remains open.
2. Fill missing NT open operations, CRT and A/W message conversion paths. At `12827ae6` ripgrep still imported unsupported `ntdll.dll!NtOpenFile` and `NtCreateNamedPipeFile` on unexercised paths. File dialogs remain scripted without hooks or custom templates. The console is virtual and has no terminal presentation or VT interpreter.
3. Exercise earlier macOS systems when available and expand quiet compute measurements to floating-point and vector-memory workloads. Only one physical Apple M1 has been exercised. Broader graphics, audio, COM, .NET, Electron, Chrome, games, installer families and general application compatibility remain open.

[Windows Blender 2.79b](https://download.blender.org/release/Blender2.79/) reported `Blender 2.79 (sub 0)`, build `f4dc9f9d68b` and Windows, then exited 0 after 8,144,911 JIT instructions with zero fallback at `e7a3d7f8`. This used selected open-source members in an ignored directory. The guest warned about an unresolved executable path and missing color data. The [4.5.18 LTS](https://download.blender.org/release/Blender4.5/) startup probe passed the MSVCP mutex initializer at `0efaf116` and reached `shaderc_shared.dll!shaderc_compile_options_set_target_env`, an external DLL absent from this partial local package. Neither a viewport nor a Cycles render has been verified.

The guest is offline. WinVerifyTrust reports TRUST_E_PROVIDER_UNKNOWN when no provider is available. PAGE_TARGETS flags are guest metadata. Full CFG enforcement is open. An unsupported service reports status 125, a null guest exit code, the stopped PC and failed service.
