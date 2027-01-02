# Transmute for Apple Silicon

Work on `feat/macos-win64-runtime` in `~/Developer/transmute` started at upstream `00745dbc881526e921e6771143c6ae0dfd6969ad`. All commits are local. The opt-in target has its own Darwin VM, PE loader, Win64 ABI, x64 interpreter, ARM64 translator and native services. No host x64 execution is required. This is a compatibility prototype for known test inputs. Use only trusted programs and disposable prefixes.

**Latest clean Release gate** at `4c2aa0bd` passed 376, failed 0, skipped 0 in 439.63 s with the macOS 27 SDK. The earlier macOS 15.2 SDK build at `8853c9bd` passed all 308 tests in 458.12 s on this same M1 running macOS 27. It includes Windows ripgrep, Notepad++ editing, 7-Zip install, archive navigation and removal, SQLite WAL, Node JavaScript, WebAssembly, shared-memory workers, child process pipes and an offscreen OpenGL context test. Both guest engines were exercised. This gate includes the deployment, floating-point, console, signal, file dialog, embedded Python, compiled C#, COM activation, WinMM and D3D11 suites. Later commits have separate checks listed below. Run these commands from the repository root.

```sh
cd ~/Developer/transmute
arch -arm64 /bin/zsh
./scripts/win64/bootstrap-llvm.sh
./scripts/win64/bootstrap-mcs.sh
./scripts/win64/fetch-7zip.sh
./scripts/win64/fetch-7zip-setup.sh
./scripts/win64/fetch-sqlite.sh
./scripts/win64/fetch-ripgrep.sh
./scripts/win64/fetch-notepad.sh
./scripts/win64/fetch-node.sh
./scripts/win64/fetch-python353.sh
./scripts/win64/fetch-benchmarks.sh
./scripts/win64/fetch-lzma-cs.sh
cmake -S . -B build-darwin -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DTRANSMUTE_DARWIN_WIN64=ON -DWIN64_NATIVE_APPS="$PWD/artifacts/win64/bench" \
  -DWIN64_NATIVE_RG="$(command -v rg)"
cmake --build build-darwin -j4
ctest --test-dir build-darwin --output-on-failure
git log --oneline 00745dbc..HEAD
```

Choose a new build directory for a fresh test. The two `WIN64_NATIVE_*` options enable matched application checks and require the indicated ARM64 releases. Omit these flags when the matching binaries are unavailable. The 7-Zip test registers only if the pinned binary is present at configure time. The installer, archive viewer, ripgrep, SQLite, Notepad++, Node and CPython tests skip when the corresponding executable is absent. The runner alone builds without LLVM cross tools with `-DBUILD_TESTING=OFF`. Python generates compact UTF-16 classification tables at build time (Unicode 15.1 here, 96 combinations in 72 pages). The runner has no Python dependency. Build output, tool packages, prefixes, archives and all third-party executables stay under ignored paths.

## Measuring compatibility

`--inspect-imports` reads a single AMD64 PE from disk. It shares the runner's import resolver, including DLL ownership, aliases, data exports and ordinals. It never creates a prefix or calls any guest code. The optional report groups missing native exports by the number of images importing them.

```sh
build-darwin/transmute-win64 --inspect-imports artifacts/win64/node/node.exe
python3 -B scripts/win64/import-coverage.py build-darwin/transmute-win64 \
  artifacts/win64/node/node.exe artifacts/win64/notepad/notepad++.exe \
  artifacts/win64/7zip/x64/7za.exe artifacts/win64/7zip/7z2606-x64.exe \
  artifacts/win64/sqlite/sqlite3.exe
```

At `c705b116`, the five images above imported 415, 633, 145, 76 and 147 slots respectively. The number of missing native bindings was 143, 85, 6, 3 and 10. A separate local survey that also included selected 7-Zip, Blender, Python, TBB and multimedia images found 1,203 distinct missing native exports across 29 files. `UnhandledExceptionFilter` was imported by 22. At `14bac149` the same 29-file set had 1,039 missing native exports and 49 separate external DLL names. The first five images had 124, 80, 5, 2 and 4 unbound native slots respectively. At `06cd15bb` the same group had 968 distinct missing native exports, 49 external DLL names and 115, 76, 1, 2 and 3 unbound slots in the five applications. At `424b6cae` it had 885 distinct missing native exports, 49 external DLL names and 94, 70, 0, 2 and 2 unbound native slots respectively. The 7-Zip Extra CLI, installed CLI and 7z.dll resolved all native imports. By `8853c9bd` the counts were 745 distinct missing native exports, 48 external DLLs and 86, 67, 0, 2 and 2 slots in the five applications. At `d7556de9` the counts were 680 distinct missing native exports, 48 external DLLs and 86, 54, 0, 2 and 2 slots in those applications. Comparing with `8853c9bd` found no newly missing names. This sample is biased toward desktop and media workloads. External DLL names are reported separately because the application may supply them. Delay imports may never execute. Neither import counts nor a single successful launch measure full compatibility. The execution tests below exercise specific behavior.

## Optional guest window presentation

The default is offscreen. The following manual command opts in to a non-activating NSPanel with a Windows x64 text field, button and color swatch. Leave off `--show-window` for automated runs and use `ctest --test-dir build-darwin -R 'win64_(m5_viewer|presentation_tests)' -V`. No visible panel was ordered during engineering. Native onscreen presentation still needs manual verification.

```sh
mkdir -p build-darwin/viewer-prefix build-darwin/viewer-home
HOME="$PWD/build-darwin/viewer-home" CFFIXED_USER_HOME="$PWD/build-darwin/viewer-home" \
  build-darwin/transmute-win64 --engine jit --stats --arg 0 --show-window \
  --prefix "$PWD/build-darwin/viewer-prefix" build-darwin/fixtures/viewer.exe
```

An independent capture test checked all 120 pixels of a clipped hierarchy, input routing, stale events and close. The scripted viewer ran three guest windows, seven paints and 21 callbacks in each engine with zero fallback. The local `build-darwin/viewer-demo` copy pins the working runner and owned PE from `8911df43`.

## Managed programs, COM, graphics and Win32

The [ECMA-335](https://ecma-international.org/publications-and-standards/standards/ecma-335/) interpreter runs in the ARM64 process. Native AMD64 entry stubs and P/Invoke targets still use the chosen x64 engine. The interpreter counts IL separately. A high JIT instruction count is not expected for a pure C# application. The optional [Mono](https://www.mono-project.com/Mono%3AAbout/) compiler and reference process are isolated test tools. The pinned ARM64 tool package targets macOS 15 or later. Omit the bootstrap on earlier systems to skip the C# compiler comparisons. The runtime has no Mono dependency.

```sh
r=build-darwin/transmute-win64
"$r" --engine jit --stats --prefix build-darwin/cli-prefix build-darwin/fixtures/managed/managed.exe 6
# The preceding process deliberately returns 42
python3 -B tests/win64/managed/compiler.py "$r" artifacts/tools/mcs build-darwin Classes
python3 -B tests/win64/managed/compiler.py "$r" artifacts/tools/mcs build-darwin Interop
python3 -B tests/win64/managed/lzma_cli.py "$r" artifacts/tools/mcs build-darwin artifacts/win64/lzma-cs/CS/7zip
ctest --test-dir build-darwin -R 'win64_(m6_(managed|com|lighting|indirect|queries|multimedia|mipmaps|instanced)|managed|csharp|nls_formats|m4_loopback|shell_paths|ucrt)' --output-on-failure
```

At `424b6cae` the first command printed `Transmute λ 91`, `127` and `720` on separate lines. Counters recorded 425 IL instructions, 38 managed calls, one native call, 34 x64 JIT instructions and zero fallback. The compiler tests compare unmodified PE32+ output at two optimization levels against Mono and checked answers on both engines. The initial five suites used 42 inputs and 168 guest launches. The exception and fault suites added 18 inputs and 72 launches. They check filters, rethrows, disposal, failed type initialization, nulls and overflow. At `bd7987c6` another 23 inputs test multicast delegates, separate assemblies, value types and garbage collection. Including both compiler modes and both x64 backends, those cases added 92 guest runs and 12 negative assembly-resolution checks. Run `python3 -B tests/win64/managed/compiler.py build-darwin/transmute-win64 artifacts/tools/mcs build-darwin LibraryClient` for managed EXE-to-DLL calls and `ctest --test-dir build-darwin -R 'managed_heap|csharp_Collection' -V` for collection. The native heap test retained two live objects out of 20,006 and peaked at 1,048,968 tracked bytes. Those counters exclude the rest of the process. The managed library surface is limited. There is no dependency on a Windows CLR.

The publisher's [LZMA SDK 26.06](https://github.com/ip7z/7zip/releases/tag/26.06) is a separate optional test workload. The bootstrap checks the archive digest and extracts only C# source. Mono compiles the original CLI as PE32+ and supplies reference output. Transmute runs the resulting file through both x64 entry paths. Python independently decodes the archive and constructs input for the guest decoder. At `ad8b82e3` encoding 1,560 bytes executed 7,246,165 IL instructions and produced 468 bytes, SHA-256 `c890c6057b1204df83cefa2e491d06c21e5ae0a2dad50f45da41f5e14ab6a8c2`. Decoding took 489,114 IL instructions. Only two x64 instructions ran in the native entry stub. These counts measure the IL interpreter separately from Reverse-FX.

## Modern OpenGL and the games corpus

`opengl32.dll` offers [WGL_ARB_create_context](https://registry.khronos.org/OpenGL/extensions/ARB/WGL_ARB_create_context.txt) with the core profile, [WGL_ARB_pixel_format](https://registry.khronos.org/OpenGL/extensions/ARB/WGL_ARB_pixel_format.txt) (one RGBA8 + D24S8 double-buffered format) and `wglSwapIntervalEXT`. A 3.2–4.1 core request gets a CGL `kCGLOGLPVersion_GL4_Core` context; 4.2+ fails with `ERROR_INVALID_VERSION_ARB` and compatibility 3.2+ with `ERROR_INVALID_PROFILE_ARB`. `wglGetProcAddress` resolves all 478 core commands through 4.1. `tools/gl/gen_gl_core.py` generates 424 typed thunks from the Khronos `gl.xml` (`gl_core_table.inc`); 54 commands that take guest pointers of computed size, sync objects or the default framebuffer are handwritten in `src/win64/graphics/gl_core.cpp`. Guest pointers go straight to the driver when the flat mapping covers them and are staged otherwise. Mapped buffers are 64-byte aligned guest shadows, copied in on map and back on explicit flush or unmap. The default framebuffer is a private FBO the size of the client area. Framebuffer 0 refers to it in every binding and query, and `SwapBuffers` reads it back into the window. `TRANSMUTE_CAPTURE_DIR=DIR` also writes frames 1, 2, 4, 8, … as PPM.

Presentation model, shared by GDI, WGL and D3D11: each top-level HWND owns an `offscreen::Surface` (a hidden accessory `NSPanel` whose content view is an `NSImageView`; `check_hidden` throws if AppKit ever shows it). Child HWNDs are `NSImageView` subviews of their parent's panel. The client area is a CPU `CGBitmapContext`. No HWND has a `CAMetalLayer`, `NSOpenGLView` or GPU drawable. GPU APIs render to private targets and call `Gui::present_window(hwnd, w, h, bgra, frame)` with a tightly packed top-down frame, which nearest-neighbour scales into the client surface and publishes to an endpoint only under `--show-window`. An empty frame asks for the client size. It must run on the AppKit main thread and returns false elsewhere, so a renderer that presents from a worker thread needs a hand-off to the GUI thread.

`devices.cpp` reports AVRT task registration. Sound, DirectInput and XInput are in [`src/win64/media/`](#sound-video-and-input-featmedia-dlls). `fallback_services.cpp` holds narrow startup entry points that games call and no other module implements yet. Dispatch consults it last.

```sh
scripts/win64/fetch-games.sh --prefix "$PWD/artifacts/win64/games/run/P"
python3 -B tests/win64/corpus/games.py build-gfx/transmute-win64 "$PWD/artifacts/win64/games/run/P" godot-gl-scene godot-gl
ctest --test-dir build-gfx -R 'win64_m6_(gl|devices)' --output-on-failure
```

At `0dafe486` [Godot 4.3](https://godotengine.org/) `--rendering-driver opengl3` reports `OpenGL API 4.1 Metal - Compatibility - Using Device: Apple - Apple M1`. It renders the project manager at 1040×639 and the bundled `tests/win64/corpus/godot-glprobe` scene: 121 presents, exit 0, sky `#194d99` = `Color(0.1, 0.3, 0.6)` on 92% of the frame and a lit box. The other titles stop before any graphics API: GZDoom 4.14.2 needs the RichEdit 2.0 class for its startup log window, DDNet 19.1 stops at an invalid MSVCRT `_lock(8)`, Chocolate Doom 3.1.1 at `ucrtbase!wcrtomb`, OpenTTD 14.1 at GDI palettes (`CreatePalette`), and Blender 4.3.2 at the `api-ms-win-shcore-scaling` API set and 167 MSVCP140 imports. Blender 4.x also needs OpenGL 4.3, which CGL does not provide. Godot's Vulkan and D3D12 drivers stop at a guest execute fault at address 0.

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

## Compatibility survey of unmodified programs

The workloads above were each developed against their own test. To measure compatibility with programs that had never been run, `scripts/win64/fetch-survey.sh` pins 13 official Windows x64 releases by SHA-256: jq 1.7.1, fd 10.2.0, bat 0.24.0, BusyBox-w64 FRP-6354, fzf 0.56.3, yq 4.44.6, curl 8.24.0, embeddable CPython 3.12.8, TinyCC 0.9.27, uv 0.5.11, zstd 1.5.6, hyperfine 1.19.0 and delta 0.18.2. They cover MSVC, MinGW (msvcrt and UCRT), Rust, Go and TinyCC output. `tests/win64/corpus/survey.py` (CTest `win64_survey_jit` and `win64_survey_interp`, skipped when the programs are absent) installs them under `C:\Apps` in a new prefix and checks 27 cases against host-computed answers. Examples: jq filters on piped input, fd and `rg --files` directory walks, BusyBox `md5sum` of a 2 MiB binary file, `sh` arithmetic, `sort` and `ls`, fzf and yq (Go), curl reading a `file://` URL, Python hashing, regex, sqlite3, zlib, file I/O and `subprocess`, TinyCC compiling a C file whose output then runs, zstd level 19 compression verified by native zstd, and delta rendering a unified diff.

```sh
./scripts/win64/fetch-survey.sh
python3 -B tests/win64/corpus/survey.py build-darwin/transmute-win64 --engine jit
```

At `0427d611` none of the 19 initial cases passed. Each program stopped at the first missing piece: the loader rejected Go relocation blocks, a short TinyCC TLS directory and three misaligned unwind entries in uv; imports from `normaliz.dll` and `pdh.dll` failed to bind; ordinary startup functions (`_set_fmode`, `__p__commode`, `_putenv`, `clock`, `rand_s`, `_fullpath`) were absent. The survey branch passes all 27 cases in both engines with zero fallback. The changes that mattered most:

| Area | Change |
|---|---|
| PE loader | Accept 2-byte aligned relocation blocks, TLS directories whose size field is short, and unaligned unwind entries, as Windows does |
| Imports | 18 more system DLLs (`normaliz`, `pdh`, `wldap32`, `netapi32`, `rpcrt4`, `powrprof`, …) bind to services or to named traps |
| Standard input | A top-level runner forwards redirected host stdin (pipe, socket or regular file) through a local socket pair. Terminals and devices remain an empty stream, so unattended runs never block |
| CRT | Text and binary defaults follow `_fmode`, which BusyBox sets directly. Before this, `md5sum` stopped at the first 0x1A byte |
| CRT | `__getmainargs`/`_configure_*_argv` expand wildcard arguments that match files and keep others literal. Before this, jq received no arguments when its filter contained `*` |
| Files | `GetFullPathNameW` is lexical and keeps `*` and `?`. Rust's `read_dir` calls it with `dir\*`, so fd and `rg --files` found nothing |
| Process | `KUSER_SHARED_DATA` is mapped read-only at `0x7FFE0000`, with interrupt, system and tick times advanced every millisecond by a host thread. Go's `nanotime` reads it directly |
| Process | `NtWaitForSingleObject`, `RtlGetCurrentPeb`, WSA event aliases, `InitSecurityInterface{A,W}` tables, `PathCch*`, token duplication and `AccessCheck`, and about 60 CRT and kernel32 entry points in `src/win64/runtime/compat.cpp` |
| Process | `CreateProcess` accepts `EXTENDED_STARTUPINFO_PRESENT`, console placement, process-group and priority flags without effect. Python's `subprocess` uses them |
| Prefix | A prefix that does not exist yet is created with `Users\Transmute\{AppData\Roaming,AppData\Local,Documents,Desktop}`, `ProgramData`, `Program Files`, `Temp` and `Windows\System32`. An existing prefix is never changed |
| Limits | The default instruction budget is unlimited. Tests and benchmarks still pass `--limit` |

`--trace` now also prints every failed `GetProcAddress` lookup as `GetProcAddress miss dll!name`. Go and other runtimes probe optional functions this way and crash later on a null pointer.

Known gaps found by the survey:

- **Programs launched from outside the prefix.** They see a synthetic `C:\name.exe` image path. TinyCC finds its headers only when installed inside the prefix, which is why the survey copies programs to `C:\Apps`.
- **Images without high-entropy ASLR.** On Windows these get stacks below 4 GiB. TinyCC 0.9.27 clears only the low 32 bits of the saved frame in its `jmp_buf`, so its error path `longjmp`s with an invalid frame. The survey avoids that path; a low-address layout for such images remains open.
- **Console.** `GetConsoleWindow` returns null. Network access is covered under [Networking](#networking).

## Wine conformance tests

Wine's `dlls/*/tests` and `programs/*/tests` programs are written to pass on real Windows. Transmute runs them unmodified, as black boxes. Nothing from Wine is committed: its source, build tree and binaries stay in the ignored `artifacts/win64/winetest/`. Only `tests/win64/winetest/baseline.json`, our own measured numbers, is tracked.

```sh
./scripts/win64/fetch-winetest.sh                  # all 338 programs; or name DLLs: kernel32 ntdll cmd
python3 -B scripts/win64/winetest.py build-wine/transmute-win64 -j2 --json results.json --logs logs
python3 -B scripts/win64/winetest.py build-wine/transmute-win64 kernel32 ntdll:rtl   # DLLs or single units
python3 -B scripts/win64/winetest.py --report results.json                         # tables again
ctest --test-dir build-wine -R win64_winetest -V   # quick subset, fails only on regressions
```

- **Fetching.** `fetch-winetest.sh` downloads the Wine 11.0 source release from dl.winehq.org (SHA-256 `c07a6857…0701`) and GNU Bison 3.8.2 (SHA-256 `9bba0214…5bf2`). macOS ships Bison 2.3 and Wine needs 3.0 or newer. The script builds Wine's tools (winebuild, widl, wrc, makedep) natively with the Xcode compiler, then builds the test programs, their import libraries and Wine's PE startup code with the pinned LLVM 21.1.8 (`--with-mingw=clang`, target `x86_64-windows`, lld-link). Every host library is disabled, and Wine itself is never built. Build paths are mapped and `/Brepro` is passed, so a rebuild is byte-identical. A full build takes about 15 minutes with one job on the M1. The programs land in `artifacts/win64/winetest/bin`, with `SHA256SUMS` and `VERSION`. The prebuilt `winetest64-latest.exe` no longer exists (404), so building from the release is the pinned path.
- **Running.** `winetest.py` lists each program's units (`--list`). It runs every unit in an APFS clone of a template prefix, with `HOME` redirected, under a timeout (default 90 s), and `-j N` runs units in parallel. Guest windows are offscreen, WinMM output is offline and the network is private, so nothing appears on the desktop or leaves the process. No unit had to be excluded; `tests/win64/winetest/exclude.txt` takes `program:unit` lines if one ever must be.
- **Unit states.**
  - `clean`: checks ran and none failed.
  - `skipped`: every check skipped, usually because `GetProcAddress` found nothing.
  - `failed`
  - `unimplemented`: the first `unimplemented Win64 service` trap.
  - `crash`: an unhandled exception, a runner error or no summary.
  - `timeout`

  The report gives a per-DLL table, the top missing services ranked by units blocked, the DLLs whose absence stops programs from loading (from `--inspect-imports`), and the most common crash causes.
- **Regressions.** `--compare baseline.json` exits 1 on any of these: a clean unit stops being clean, a unit that ran crashes, times out or traps, a unit passes fewer checks (or gains failures that no added checks explain), or a program stops listing its units. The default CTest entry `win64_winetest` (label `winetest`) runs the baseline's `quick` subset: 217 units, about 70 s, three runs with no change. `d3d8_test:visual` and `d3d9_test:visual` stay out of it: they need 15 to 20 s here but pass the 60 s limit on the CI machines, so only the full run covers them. It skips with 77 when the programs are absent. Configure with `-DWIN64_WINETEST_FULL=ON` to add `win64_winetest_full` (label `winetest-full`) for all units. After runtime work, refresh the baseline with `--write-baseline tests/win64/winetest/baseline.json`; it re-runs the quick subset three times and drops units that change. CI builds only the DLLs in the quick subset (`--quick-dlls`) and caches them.

Current baseline, with the second round of `feat/media-dlls` merged: 250 programs load (88 do not) with 678 units: 207 clean, 112 skipped, 180 failed, 62 stopped at a missing service, 108 crashed and 9 timed out; 14,411,833 checks executed and 165,047 failed. Newly clean are `amstream:amstream` and `evr:evr`. The commit limit came after this run; 140 units compared again with it showed no regression.

Previous baseline, with the second part of `feat/core-gaps` merged: 250 programs load (88 do not) with 678 units: 205 clean, 112 skipped, 179 failed, 63 stopped at a missing service, 110 crashed and 9 timed out; 14,387,862 checks executed and 165,639 failed. `regedit.exe:regedit` went from 894 failures to 2, and `kernel32:sync` from 2,096 to 96. `msvcrt:misc` hung at first, because a child of `_popen` inherited the parent's end of its own pipe; its number comes from a run after that fix. `ddraw:ddraw1` fails one more check, the same as a build without this merge. Units that take more than 30 s are left out of the quick subset (`dssenh:dssenh` 70 s, `reg.exe:import`, `regedit.exe:regedit`).

**Memory that a program may commit.** Windows refuses a commit beyond memory and page file; macOS grants any size and stops processes once the pages are used. Krita asked for 279 GB (its Qt reads a count that the missing `GetDisplayConfigBufferSizes` never set) and filled the Mac four times. `VirtualMemory` now counts committed pages and heap chunks and fails with error 1455 beyond `host::commit_limit()`: twice the memory of the machine, or `TRANSMUTE_COMMIT_LIMIT` in MiB, which CTest, `winetest.py` and `apps.py` set to 8192. Child processes inherit the setting; each process has its own count. Not counted: images, mapped views, sections and what the runtime itself allocates.

**Units that need prompt timers.** The macOS machines of GitHub can wake a waiting thread more than 100 ms late. `taskpolicy -b` in front of `winetest.py` gives the same effect on any Mac (timers about 200 ms late). `winmm:wave` failed that way because the player reported several finished buffers at once and a program that waits on one event per buffer missed some; the reports are now spread over the next periods. `quartz:systemclock` checks that a semaphore released every 100 ms is not released once more before `Unadvise`, which a late thread cannot promise. It is listed as `flaky`: it runs, but is not compared.

Previous baseline, with `feat/media-dlls` merged: 250 programs load (88 do not) with 678 units: 199 clean, 118 skipped, 178 failed, 63 stopped at a missing service, 106 crashed and 14 timed out; 13,830,478 checks executed and 163,932 failed. The failures of `kernel32:process` vary from run to run (405 to 412 on one build). `windows.media.devices:devices` was skipped before and now runs into its first missing WinRT class. Units that loop until sound or data arrives (`quartz:mpegsplit`, `xaudio2_7:xaudio2`) run a different number of checks each time, so the comparison accepts up to a quarter fewer checks in a unit that is clean both times. `openmpt-play` in `apps.py` times out until `feat/gui-apps` brings MDI activation. With `--compare`, `winetest.py` runs a unit that did worse again, alone and up to twice, and prints the checks that failed. It reports a unit that passes then as `UNSTABLE`; anything that fails every time stays a regression. `winmm:wave` failed two checks once on the GitHub runner and never here (11 runs, most under heavy load), so its cause is not known.

Previous baseline, with `feat/core-gaps` merged: 227 programs load (111 do not) with 621 units: 140 clean, 126 skipped, 173 failed, 59 stopped at a missing service, 109 crashed and 14 timed out; 13,754,964 checks executed and 163,916 failed. Five units that were skipped or executed nothing before now run and stop later (`ntdll:pipe`, `ntdll:reg`, `wininet:http`, `wininet:internet`, `wininet:urlcache`). `shell32:shellpath` now runs its child process and shows that relocated user folders in `User Shell Folders` are ignored. `regedit.exe:regedit` fails three more checks because `RegDeleteKeyA` now succeeds; there is no `regedit.exe` in the runtime yet, so its other results mean little. `ddraw:ddraw4` fails one more check, also on a runner without this branch. Of the failed checks, 104,028 are in `oleaut32:vartest`, which did not run before. `mscoree:comtest` counts as clean, but it skips its real work because it needs `csc.exe`.

Previous baseline, with `feat/gdi-dwrite-crashes` merged: 227 programs load (111 do not) with 621 units: 124 clean, 134 skipped, 156 failed, 95 stopped at a missing service, 104 crashed and 8 timed out; 9,047,250 checks executed and 57,288 failed. No unit is below the previous baseline and 14 became clean. The number of checks doubled because the `gdi32` bitmap and DIB units now run to the end.

Previous baseline, with `feat/gui-apps` merged: 227 programs load (111 do not) with 621 units: 110 clean, 134 skipped, 157 failed, 95 stopped at a missing service, 117 crashed and 8 timed out; 4,856,432 checks executed and 58,175 failed. No unit is below the previous baseline. The merge first broke four `ddraw` units (a nested `SetCooperativeLevel` call undid the outer one once activation messages arrived synchronously) and exposed that `GetDCEx` read its region in window instead of screen coordinates. `kernel32:time` went from 734 to 60 failures with daylight rules in the time zone conversions; before that its result depended on the hour of the run.

Previous baseline, with `feat/blender` and its checkpoints of `feat/core-gaps` and `feat/gui-apps` merged: 227 programs load (111 do not) with 621 units: 109 clean, 134 skipped, 147 failed, 101 stopped at a missing service, 124 crashed and 6 timed out; 4,830,870 checks executed and 58,896 failed. Eight units became clean (`advapi32:cred`, three of `dnsapi`, three of `netapi32`, `msvcp140_1`). Seven are below the previous baseline, all looked at:

- `kernel32:process` runs to its end again: `SetThreadContext` reaches the first thread of a suspended child (see [below](#kernel-crt-security-and-network-services-featcore-gaps)).
- `services.exe:service` times out. Commit `785d3287` on `feat/core-gaps` fixes it.
- `kernel32:directory` and `ws2_32:afd` lose one or two checks because native calls now report `STATUS_INVALID_HANDLE` where a stub returned success.
- `crypt32:cert` crashes and `crypt32:base64` fails three more checks after a failed call left a `malloc` block unwritten. The result depended on what the previous block contained. The calls themselves are missing: `CertCreateSelfSignCertificate`'s key provider property and `CryptBinaryToStringW` with `CRYPT_STRING_BINARY`.
- `shcore:shcore` was skipped as a whole and now runs up to a missing export.

Previous baseline, with `feat/ddraw-d3d8` merged as well: 227 programs load (111 do not) with 621 units: 101 clean, 136 skipped, 145 failed, 110 stopped at a missing service, 125 crashed and 4 timed out; 4,766,877 checks executed and 57,542 failed. The only unit below the previous baseline is `kernel32:process` (712 failures instead of 709, three fewer checks run); that was not investigated. `d3d9_test:visual` no longer crashes: managed, system-memory and scratch textures keep their mip levels in one block, so `test_mipmap_upload` can write them all through level 0's pointer. Dynamic default-pool textures still have one block per level. `kernel32:change` and `vulkan-1:vulkan` are listed as flaky.

Previous baseline, with `feat/gui-threads`, `feat/com-typelib` and `feat/kernel-jobs` merged: 224 programs load (114 do not) with 608 units: 97 clean, 138 skipped, 135 failed, 110 stopped at a missing service, 123 crashed and 5 timed out; 4,499,491 checks executed and 58,235 failed. No unit is worse than its best result on main or on the merged branches, except `msftedit:richole` (it now reaches the missing IRichEditOle). `kernel32:change` varies between 29 and 34 failures and is listed as flaky.

Previous baseline: 222 programs load (116 do not) with 605 units: 91 clean, 137 skipped, 113 failed, 145 stopped at a missing service, 117 crashed and 2 timed out; 4,448,558 checks executed and 52,009 failed. Three units used to produce 97% of all failures: atom names that do not fit (`kernel32:atom`, now clean), `GetTempPath` ignoring TMP (`kernel32:path`, 55 left) and NTDLL character classes (`ntdll:string`). 33,023 of what remains is one `toupper` loop in `ntdll:string`. It expects `?` for a lone high byte, because the ANSI code page here is UTF-8. NTDLL's `toupper` leaves such bytes alone on purpose, since replacing them would corrupt UTF-8 text.

Baseline after `feat/richedit-gdi` (RichEdit, GDI paths and text queries, DirectWrite interop): 222 programs load (116 do not) with 605 units: 90 clean, 137 skipped, 114 failed, 145 stopped at a missing service, 117 crashed and 2 timed out; 4,448,554 checks executed and 503,147 failed. gdi32 `path`, `dc`, `brush` and `font` and gdiplus `font` now run instead of stopping at a missing service; riched32 `editor` fails 224 of 828 checks (was 520 of 806). `gdi32:dib` and `gdi32:metafile` now crash in the test program after the services they used to stop at, and `msftedit:richole` crashes on the missing IRichEditOle.

Baseline on `feat/com-typelib` alone: 222 programs load (116 do not) with 605 units: 91 clean, 137 skipped, 114 failed, 142 stopped at a missing service, 119 crashed and 2 timed out; 4,401,707 checks executed and 500,478 failed. Ten units moved past a missing service, and five of those now crash later in the test. `vulkan-1_test:vulkan` is listed as `flaky` with its usual result (1,208 checks, 42 failed): it dies with host signal 11 in about one run in eight, 4 of 30 both here and on `feat/app-compat` without this work. The stack is `MVKSwapchain::beginPresentation` in MoltenVK, called from a Metal completion queue. The full run itself hit that crash, so the entry was corrected by hand.

Baseline on `feat/kernel-jobs` alone (jobs, debugging, loader and thread services, crypt32, secur32 and Winsock; see [that section](#kernel-crypt32-sspi-and-winsock-featkernel-jobs)): 222 programs load (116 do not) with 605 units: 95 clean, 137 skipped, 128 failed, 127 stopped at a missing service, 114 crashed and 4 timed out; 4,386,841 checks executed and 503,670 failed. Under two loaded workers `vulkan-1_test:vulkan` sometimes dies with a host SIGSEGV and `d3d9_test:visual` sometimes crashes at its start. Both pass when re-run alone, so vulkan is listed as flaky and the visual entry records the stable run.

Previous baseline, with all of the above merged (Win32 core, built-in Direct3D 9, the real-app blockers, and the Vulkan window-system exports): 222 programs load (116 do not) with 605 units: 90 clean, 137 skipped, 110 failed, 152 stopped at a missing service, 114 crashed and 2 timed out; 4,368,947 checks executed and 498,977 failed. Wine's vulkan unit now runs 1,208 checks instead of stopping at `vkCreateWin32SurfaceKHR`, and `d3d9_test` runs all four units to the end.

Baseline after the Win32 core work on `feat/win32-core` alone: WinRT strings, activation-context lookups, NT counted strings and SIDs, WinEvent hooks, shlwapi text, URL and path services, `SHGetDesktopFolder`, bind contexts and the running object table, RPC UUIDs, UTF-7, and the runner-fault fixes below. All 338 programs, two workers:

- **117 programs do not load** (was 119; mlang and shlwapi now load). The largest remaining gaps are d3d9 16, msvfw32 7, mfplat 6, msdmo 6, dxva2 5, mf 5, d3dcompiler_47 4, ddraw 4, odbccp32 4, d3d10 3 and d3d10_1 3.
- **The other 221 programs have 601 units** (the previous baseline is in brackets):

  | clean | skipped | failed | missing service | crash | timeout |
  |---:|---:|---:|---:|---:|---:|
  | 87 (51) | 137 (134) | 94 (54) | 170 (246) | 111 (102) | 2 (2) |

  Units that used to stop at a missing service now run further, so failures and crashes rose with them. No clean unit regressed.
- **Checks.** 3,979,977 executed and 494,270 failed (was 1,063,754 and 250,734). Units that now run to completion account for the new checks: `ntdll:unwind` (334,422 checks, 90 failed; it used to stop with "unwind data outside image"), `kernel32:path` (202,536 checks, 99,377 failed), `kernel32:codepage` (263,345 failures down to 238) and `kernel32:format_msg`.
- **Runner errors fixed.** `unterminated guest string` in kernel32 `codepage` and `format_msg` and kernelbase `path`; the guest fault in kernel32 `fiber` (a thread ending on a fiber freed the fiber's stack); and `debugger`, which now reaches `WaitForDebugEvent`. kernel32 `loader` and `thread` still crash. kernelbase `path` crashes in the test after an activation-context call fails.
- **Top missing services:** `LoadTypeLib` 3, `QuerySecurityPackageInfoA` 3, then 2 each for `CertAddEncodedCertificateToStore`, `CryptEncodeObjectEx`, `BeginPath`, `ImmDisableIME`, `WaitForDebugEvent`, `NtQueryObject`, `CreateILockBytesOnHGlobal`, `StgCreateDocfile`, `RpcStringBindingComposeA`, `SetupOpenInfFileA` and `WinHttpSetStatusCallback`.
- **Resolved disagreement.** In `ntdll:unwind`, `RtlAddFunctionTable` succeeds on Windows for unaligned, empty and repeated tables. `function_tables.cpp` and its fixture now agree with Windows (`feat/kernel-jobs`). `RtlAddGrowableFunctionTable` keeps its sorted-entry rule.

Previous baseline, after merging the GUI, CRT, network, graphics and Direct3D work and binding combase to the ole32 COM services: 119 programs did not load; 219 programs had 589 units (51 clean, 134 skipped, 54 failed, 246 missing service, 102 crash, 2 timeout); 1,063,754 checks executed and 250,734 failed.

First baseline, at the commit that added it. All 338 programs ran in 4.6 minutes with two workers:

- **158 programs do not load.** They import DLLs Transmute does not provide: combase 40, d3d9 16, msvfw32 7, mfplat 6, msdmo 6, dxva2 5, mf 5, d3dcompiler_47 4, ddraw 4, odbccp32 4 and 94 others. Wine's import libraries bind forwarded exports to their final DLL, so COM programs import `combase.dll!CoCreateInstance` and similar rather than ole32. Windows exports both.
- **The other 180 programs have 538 units:**

  | clean | skipped | failed | missing service | crash | timeout |
  |---:|---:|---:|---:|---:|---:|
  | 48 | 133 | 37 | 230 | 89 | 1 |

  Most clean units ran fewer than 25 checks.
- **Checks.** 1,057,238 executed and 248,803 failed. `kernel32:atom` alone executed 1,049,715 of them; without it, 7,523 checks ran and 4,490 passed.
- **Top missing services by units blocked:**
  - `FindActCtxSectionStringA` 8
  - `MsgWaitForMultipleObjects` 7
  - `GetExitCodeProcess` 6
  - `SetWinEventHook` 6
  - `SHGetDesktopFolder` 5
  - `RtlInitUnicodeString` 4
  - `CreateBindCtx` 4
  - `LoadTypeLib`, `QuerySecurityPackageInfoA` and `SetWindowsHookExA` 3 each
- **Crashes.** 74 are guest access violations caught by the test's own filter: 48 inside test code, often after an earlier call failed, and 28 calls through a null pointer, typically a function that `GetProcAddress` did not find. The rest are runner errors:
  - `unterminated guest string` (kernel32 `codepage`, `format_msg`; kernelbase `path`)
  - guest faults (kernel32 `fiber`, `loader`, `thread`, `path`, `debugger`)
  - `AMD64 SEH: unwind data outside image` (ntdll `unwind`)

  `kernel32:toolhelp` times out.

Two runtime gaps blocked the harness itself and are fixed here: `kernel32/ntdll!__chkstk`, which every frame larger than a page calls, and `IsBadStringPtrA/W`, through which Wine's `wine_dbgstr_*` formats every string it prints.

## Networking

`--network private|host` selects the guest's network (`Launch::network`). Child processes inherit it.

| | Private (default) | Host |
|---|---|---|
| Sockets | TCP and UDP over IPv4 (`loopback.cpp`), TCP also between a program and its child processes. Blocking and non-blocking, `select`, `WSAPoll`, `WSAEventSelect`/`WSAEnumNetworkEvents` with kernel events, `WSAAsyncSelect` window messages, socket options and `WSAIoctl`. Wildcard (`INADDR_ANY`) binds share the loopback port space (see below). `WSARecvMsg`, `WSASendMsg` and `WSAPoll` are also reachable through `SIO_GET_EXTENSION_FUNCTION_POINTER` | Darwin sockets (`host_sockets.cpp`). TCP and UDP over IPv4 and IPv6, everything in the private column, plus overlapped `WSASend`/`WSARecv`, IOCP and completion modes, APCs, `AcceptEx`, `ConnectEx`, `DisconnectEx`, `GetAcceptExSockaddrs`, `WSARecvMsg`, `WSASendMsg` and `WSAPoll` through `SIO_GET_EXTENSION_FUNCTION_POINTER`. `errno` values map to WSA errors |
| Names (`resolver.cpp`) | Numeric hosts, `localhost` and the guest host name `TRANSMUTE`. Anything else returns `WSAHOST_NOT_FOUND` | The macOS resolver. `getaddrinfo`/`GetAddrInfoW`, `getnameinfo`, `gethost*`, `getserv*`, `getproto*` and `inet_*` results live in guest heap memory |
| IP Helper (`interfaces.cpp`) | One loopback interface, 127.0.0.1/8, LUID `0x18000000000000`, index 1 | `getifaddrs` interfaces with MACs, MTUs and counters. Gateways come from the PF_ROUTE default routes and DNS servers from `/etc/resolv.conf`. `GetBestRoute2` asks the host stack which source address a UDP socket would use |
| WinINet and WinHTTP (`http_client.cpp`) | Requests reach servers that listen inside the guest. Others fail with `ERROR_INTERNET_NAME_NOT_RESOLVED` (12007), or `ERROR_INTERNET_CANNOT_CONNECT` (12029) for loopback hosts | Synchronous and asynchronous HTTP/1.1 with redirects, chunked bodies, uploads, header queries and timeouts. HTTPS uses Network.framework, and `SecTrust` checks the server against the macOS trust store. Certificate errors map to `ERROR_INTERNET_INVALID_CA`/`SEC_CERT_*` or `ERROR_WINHTTP_SECURE_FAILURE`, and security flags relax them. Status callbacks report the steps, in the calling thread or, for an asynchronous session, in a worker; a TLS connection reports only name resolution and failures |

crypt32 system stores (`ROOT`, `CA`, `MY`, …) open empty (`cert_store.cpp`). Python therefore starts, but OpenSSL programs that load Windows roots cannot verify servers. `SSL_CERT_FILE` with a PEM bundle is the workaround.

`WSAConnectByNameA/W` resolves through the active resolver and connects to the first address that accepts. `WSALookupServiceBegin/Next/End` validate their arguments and enumerate nothing. `WSARecvMsg` runs as `WSARecvFrom` and always returns an empty control buffer, so `IP_PKTINFO` is not reported. `getaddrinfo` accepts `[v6]` and `[v6]:port` literals.

**Private wildcard binds.** The private namespace has exactly one interface, 127.0.0.1. A bind to 0.0.0.0 succeeds and the socket listens or receives on that port of the loopback port space, so the only traffic it can see comes from guest sockets of the same process tree. No host network socket is opened, so isolation is unchanged. `getsockname` reports 0.0.0.0 until the socket is connected, as Windows does for a wildcard bind. Specific addresses other than 127.0.0.1 still fail with `WSAEADDRNOTAVAIL`, and IPv6 sockets fail with `WSAEAFNOSUPPORT`, so dual-stack programs such as DDNet fall back to IPv4.

Tests:

- `win64_network_sockets` runs `tests/win64/network/network.c` phases in both modes.
- `win64_network_http` runs the WinINet/WinHTTP fixture against `http_server.py`, plain and with a throwaway self-signed certificate.
- `win64_network_apps` runs unmodified curl, Python 3.12 and node against a loopback server. In host mode, node runs both an HTTP client and its own server.

Servers bind 127.0.0.1 or ::1 only. Run these tests outside any sandbox that blocks loopback TCP between processes.

Gaps:

- Private sockets have no overlapped I/O or IOCP. libuv (node) and other completion-based runtimes need host mode. Blocking Winsock calls run queued APCs while they wait.
- No AFD (`\Device\Afd` `IOCTL_AFD_POLL`), which tokio/mio uses. uv also stops earlier: its interpreter query fails with "Access denied".
- No `WSADuplicateSocket`, raw sockets, multicast group options, `IP_PKTINFO` control data, or the `Notify*Change` callbacks.
- WinINet/WinHTTP: no proxies, authentication other than Basic, cache, WebSockets or FTP. Cookies last as long as the process.
- No Schannel (TLS through SSPI) or Kerberos; secur32 offers Negotiate and NTLM only (see below). crypt32 has no trusted roots and does not fetch AIA issuers or revocation data.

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
| `5e000d9a`, `d3f5a7ff` | CRT search, sort and nested callbacks. Clang FH3 catch handlers resume in the correct function and destroy each C++ exception once at both optimization levels |
| `9a384a80`, `3f79c185`, `b9bef835`, `d2d3282e` | Noncanonical data and control transfers, instruction length, single stepping and REP restart, cache-line instructions and prefix checks |
| `33471fd4`, `3a42ff90`, `347f0140`, `8ac12d0c`, `27223707`, `db8e78e3` | Native open and pipe calls, restartable copies, rollback of failed replacements, volume metadata, independent reopened handles, unbuffered I/O and NT pipe quotas |
| `6488b248`, `b4639e88`, `ae0709f6`, `df9339d6`, `48020433`, `3fe977df` | Archive rename, cancel and reopen with 7-Zip File Manager. ANSI and Unicode messages, lists, trees, progress controls and dialog access keys |
| `8c2f7ec2`, `b1f9d613` | Nine compute workloads plus whole-application timing. Guarded AVX loops with precise restart, 5,600 seeded cases including exceptional values |
| `c751ae74`, `9c870301`, `ce5a366f`, `948acf5b` | Primary thread and process statuses differ when workers outlive their creator. 672 repeated process exit checks. Virtual process, thread and window owners, OpenThread, rights, names and affinity |
| `0fc1010a`, `7fe33f85`, `ba4b7208` | 1,275 SIMD operand forms, XGETBV extended state, XSAVEOPT and compact XSAVEC with XRSTOR validation |
| `85a8817e`, `f09cec30`, `e72942e9`, `424b6cae`, `ad44c056` | D3D11 instancing, mip and array texture views, DXBC lighting, Metal indirect draws and visibility queries. Overlapping ranges returned 512, 128, 0, 256 and 384 samples. 22 graphics checks passed |
| `7cd15e18`, `c41c09c3`, `51023448`, `04474206`, `efaf6d2a` | COM guest DLL class factories and apartment registration, IMalloc, HGLOBAL streams, reentrant IPersistStream saves and reconstruction |
| `7def5ffe`, `3ac6757e`, `60d2098d`, `133232da`, `72834e87`, `3a62dd82`, `fc8d7997` | PE CLI directory, CIL execution, P/Invoke, managed references, primitives, static data, generic methods and classes, virtual and interface calls |
| `033f0f77`, `b070c0b4`, `d45915f2`, `3ea643ba` | Private Winsock stream connections, 773 locale cases, shell path and task allocator tests. WinMM rendered 29,039 stereo frames with checksums and 266 guest callbacks per engine |
| `416dfe52`, `e366187d` | SAFEARRAY dimensions, bounds, resizing, typed deep copies, nested locks, by-reference VARIANT values, COM AddRef reentrancy and rollback. 47 checks passed |
| `db217b46`, `3827009e`, `5dfceb40` | UCRT common formatting and checked strings. The old implementation wrote three bytes before an inaccessible terminator. The regression verifies the original bytes survive. 263 results and 30,116 bytes per engine |
| `bd9e9dd4`, `bee33ff3` | Managed exception filters, cleanup and class initialization failure caching. 23 checks passed, including C# output at two optimization levels |
| `9fc50098`, `d71975b4`, `4ae30a83`, `bd7987c6` | Managed delegates, calls between unsigned sibling assemblies, struct copies and boxing, and nonmoving collection at IL boundaries. Calls through the sibling DLL matched 24 runs and 12 rejection cases. The GC gate passed 28 tests |
| `cd0d6e05`, `a0f2cfe4`, `835d7f19` | Win64 ITypeInfo, IDispatch, Automation conversions and mixed callbacks using both XMM and integer arguments. 60 tests passed, including signed zero and NaN results |
| `784fab46`, `3b6f4dad`, `8853c9bd` | DXGI factories and adapters, flip-model buffers, dirty rectangles and scroll. Seven frames and 476 pixels. Dynamic textures and 16 formats with 1,245 texels, 35 Metal draws and 5,715 bytes of readback. 26 tests passed |
| `38ed6dcd` | Typed OpenGL vertex and array draws in CGL. 12,288 bytes verified with a geometric oracle, 24 tests passed |
| `857a4ba5`, `aeeff5d7` | Isolated IPv4 UDP sockets, synchronous WSABUF sends and receives, including complete span validation before a short send. 66,143 bytes, 61 error outcomes, 15 workers per engine, 32 tests passed |
| `c68474b9`, `c9ab7444` | Frozen [Toolhelp snapshots](https://learn.microsoft.com/en-us/windows/win32/api/tlhelp32/nf-tlhelp32-createtoolhelp32snapshot), 32-bit BOOL stack slots for handle duplication, and [PSAPI](https://learn.microsoft.com/en-us/windows/win32/api/psapi/nf-psapi-enumprocessmodulesex) module, path and process queries. 36 and 31 tests passed respectively |
| `925048d9` | Suspended process creation and guest image enumeration. The test passes a 114 KiB environment, checks A/W calls and tests termination and abandonment before the first guest instruction |
| `84394aeb`, `24b70f16`, `d659f8bc` | Offscreen GDI shapes, origins, text and raster modes, OpenGL shared textures and pixel transfer, isolated guest display settings, cursor and DPI state. The first two suites check 37,188 and 6,360 bytes respectively |
| `86fd4b11`, `e009c0fa`, `bb62ac5e` | WIC decode and encode with ImageIO, bounded in-memory streams and reentrant guest IStream. PNG CRCs, decompressed bytes, alpha and invalid images checked. 58 tests passed |
| `90f72bb2`, `bc9a27c7`, `8f893736`, `d9b10da9`, `27fdb972`, `f0302c6a` | C# lists, arrays, dictionaries, Unicode strings, StringBuilder and System.IO under guest sharing checks. The report test verifies exact guest files in 20 executions across two compiler modes and both engines |
| `3ba88a0e`, `bcdf7cb2`, `d7556de9` | D3D11 post-processing, indirect draw and compute dispatch, typed, raw and structured buffers, shader branches and compressed textures. Compute readback checks 308 texels. 32 checks passed |
| `bb3039aa` | Offline WinINet and WinHTTP URL and HTTP date operations. 200 vectors, 23,870 bytes per engine. No host network access |
| `14f0bae8` | Fast page and executable block lookups, inline integer conditions and longer read-only code blocks. 12,288 predicate cases including 2,560 faults, 72 checks passed |
| `bbc8315d`, `a22231ac` | Shell item and PIDL resolution, offscreen file open and save dialogs with selection, cancellation, observer vetoes and reentry. 65 checks passed |
| `381cecaa` | MSVCRT and UCRT path, open, positioning, error and closed-stream behavior. 120 records, 2,952 bytes and three output files per engine and CRT. 48 checks passed |
| `25b6793a`, `95699d80` | Codecs, guest paths, streams, binary I/O and deferred LINQ with indexed operations, multiple enumerations and checked aggregates. 39 tests passed |
| `d1c5096f` | D3D11 cube array views and multiple render targets. 480 cube and 768 independent output pixels checked. 34 tests passed |
| `cad8f0a1` | Guest shell folder callbacks and OLE clipboard ownership between apartments. 37 reentrant callbacks, 214 calls, 2 workers and 2,519 x64 instructions. 69 tests passed |
| `befacc42` | Win64 P/Invoke strings, buffers, aliases and byrefs. The same C implementation runs as a native ARM64 reference library and an AMD64 guest DLL. 24 C# guest runs, 3,792 IL, 17,312 x64. 40 tests passed |
| `2fabfb24` | Run up to 32 short linked blocks under a bounded guest memory lock. Explicit tests cover 110 instruction budgets, precise RMW failure and retry, SMC, service slots, lock-prefixed updates and single step. 77 tests passed |
| `e8314c7e` | D3D11 vertex texture fetch and WGL lighting, transforms, clipping, depth and stencil. 640 vertex-textured pixels and 10,752 bytes of CGL readback. 36 tests passed |
| `3437a35d` | Report disk-loaded blocks separately from same-process reuse. Add matched [Node 24.24.0](https://nodejs.org/download/release/v24.24.0/SHASUMS256.txt) and [SQLite 3.55.0](https://www.sqlite.org/download.html) ARM64 benchmarks. 29 tests passed |
| `6cca8b1e`, `adfa6ebe` | Inline live arithmetic flags on ARM64. 28,505 inputs included 193 expected faults. Recycle 2 MiB code slabs up to 16 MiB per engine. 96 simultaneous engines passed after an earlier failure at engine 65 |
| `4768e846` | Checked CRT input conversions across 48 narrow and wide entry points. 167 records consumed 13,360 bytes, 50 tests passed |
| `fd7a1738`, `b151f325`, `cc21b018` | Compact sparse shader bindings, handle dynamic constant buffers, synchronize D3D11 compute workgroups, and expose typed views of shared color and depth textures. Verified 512 atomic lanes and 384 sampled float4 values |
| `b6b71903`, `bb7fa5d3`, `35e75f5f`, `3fd7ddaa`, `5bdcd7f2` | Reentrant OLE drop targets, thread-local error objects, shell streams, WIC filename I/O and cancellable multi-item shell operations. 89 guest callbacks in the file-operation case |
| `7edf9b72`, `edd6742c`, `f781a369`, `6538746d`, `ad8b82e3` | CIL reflection, task continuation, checked arithmetic, file streams, enums, ArrayList and the original LZMA CLI. 50 checks passed at the last checkpoint |
| `4c2aa0bd`, `e0d60bd` | ARM64 linked dispatch, register caching and deferred flags. 65,536 condition and fault cases, 2,048 generated programs and a full 376-test clean build. The follow-up passed 18 checks, including failed CMPXCHG8B and CMPXCHG16B operations with RAX or RDX as the address base |
| `d4bd8f9a` | `SuspendThread`, `GetThreadContext` and `SetThreadContext` for guest threads. Nested counts up to 127, rendezvous at instruction boundaries or thread-API waits, editable `CREATE_SUSPENDED` entry contexts. 388 of 389 tests passed, 1 optional case skipped |
| `27bf81a1`, `417bba68` | Flat guest memory with inline JIT accesses, automatic TSO order for multi-threaded guests and longer lock-free chains. 393 tests ran, 392 passed and 1 optional case skipped |
| `feat/app-compat` | Compatibility survey of 13 unmodified third-party programs, 27 cases passing in both engines (none passed before). Loader leniency, stdin forwarding, `_fmode`, wildcard arguments, lexical `GetFullPathNameW`, `KUSER_SHARED_DATA`, Go and Python process services. 395 tests ran, 394 passed and 1 optional case skipped. Paired ripgrep 16.8 MB median 173.5 → 173.3 ms (21 pairs) and `--version` launch 16.0 → 16.2 ms (31 pairs), both within noise |
| `58054b5d`, `7a11eae7`, `0dafe486` | OpenGL 3.3–4.1 core on CGL through WGL_ARB_create_context and WGL_ARB_pixel_format: shaders, instancing, persistent and explicit-flush mapping, uniform blocks, FBO blits, fences and swap, 6,144 pixels per engine. Godot 4.3 GL project manager and a 3D scene render; offscreen device DLLs and icon resources, 32 pixels |

The optional `--events FILE` sends a UTF-8 script to guest windows only. Each line names `main`, `focus` or `class=Edit` and an operation such as `text A`, `keydown 0x41`, `keyup 0x41`, `char 0x3a9`, `command 0x501` or `close`. `class=SysListView32 expect-row 0 Ω.txt` checks guest row zero. A response such as `class=#32770 command 7` must match an offered dialog button. A line `wait 5000` holds the next action back for that many milliseconds from the moment its target could take it, for games that draw without end. Leftover events fail the run. `win64_m5_scripted` verifies the saved UTF-16LE bytes `41 00 a9 03`. This uses no host keyboard events or Accessibility permission.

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

Use a quiet machine. LLVM 21.1.8 -O2 compiled each source twice. The register kernel performs 262,144 rounds. Indexed scalar loads, conditional calls and integer vectors perform 131,072 rounds each. The five AVX kernels perform 131,071 each. Python independently derives all nine checksums. These measurements used `b1f9d613`. Nine warm pairs alternate AB and BA after a cold first call, excluding PE load. Percent is the median of 100 × native / translated. Totals include cold execution. Peak RSS includes the benchmark harness.

| Work | Mode | ARM64 µs | Guest cold µs | Guest warm µs | Native % (min–max) | JIT instructions | Interpreted | Fallback | Peak RSS bytes |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| register | jit | 500.291 | 535.917 | 516.625 | 96.839 (96.187–101.731) | 20971570 | 0 | 0 | 1949696 |
| register | interp | 491.125 | 147514.125 | 146745.417 | 0.335 (0.329–0.337) | 0 | 20971570 | 0 | 1851392 |
| indexed | jit | 338.791 | 399.541 | 339.792 | 99.706 (98.188–102.704) | 17039540 | 0 | 0 | 1966080 |
| indexed | interp | 338.709 | 141290.542 | 138276.125 | 0.238 (0.236–0.249) | 0 | 17039540 | 0 | 1867776 |
| calls | jit | 473.291 | 520.709 | 476.458 | 99.341 (98.645–100.009) | 16384480 | 0 | 0 | 1966080 |
| calls | interp | 500.541 | 120876.625 | 120589.583 | 0.411 (0.381–0.432) | 0 | 16384480 | 0 | 1867776 |
| vector | jit | 490.917 | 541.041 | 491.708 | 99.848 (95.515–100.025) | 14418200 | 0 | 0 | 1998848 |
| vector | interp | 491.166 | 145154.875 | 145006.708 | 0.341 (0.327–0.351) | 0 | 14418200 | 0 | 1916928 |
| add_reg | jit | 127.042 | 191.917 | 130.584 | 97.381 (96.062–100.254) | 3932980 | 0 | 0 | 1998848 |
| add_reg | interp | 122.917 | 33683.125 | 33766.875 | 0.368 (0.354–0.377) | 0 | 3932980 | 0 | 1900544 |
| fma_reg | jit | 175.500 | 255.542 | 179.750 | 97.635 (97.455–97.681) | 3933040 | 0 | 0 | 2015232 |
| fma_reg | interp | 175.500 | 37632.833 | 37084.667 | 0.458 (0.437–0.479) | 0 | 3933040 | 0 | 1884160 |
| add_mem | jit | 122.750 | 191.292 | 126.625 | 96.940 (96.624–97.297) | 7865200 | 0 | 0 | 2031616 |
| add_mem | interp | 127.125 | 63002.667 | 66348.584 | 0.192 (0.179–0.194) | 0 | 7865200 | 0 | 1884160 |
| fma_mem | jit | 166.792 | 239.584 | 170.917 | 97.586 (95.841–97.684) | 7865180 | 0 | 0 | 2015232 |
| fma_mem | interp | 163.875 | 67955.375 | 67383.167 | 0.244 (0.239–0.254) | 0 | 7865180 | 0 | 1900544 |
| int_mem | jit | 81.834 | 126.416 | 82.792 | 98.892 (98.398–98.943) | 7864600 | 0 | 0 | 1982464 |
| int_mem | interp | 82.167 | 57855.583 | 57694.291 | 0.142 (0.140–0.145) | 0 | 7864600 | 0 | 1884160 |

These are isolated microbenchmarks on this M1. They exclude loading and application I/O. All builds and tests were paused during measurement. Each experiment used identical native and PE objects in baseline, candidate, candidate, baseline order.

* Scalar link medians were 3.149%, 96.583%, 96.689%, 3.818%. Dispatches fell from 2,621,460 to 670. A noisy unisolated 49–150% run was excluded.
* Vector link medians were 7.465%, 99.812%, 98.929%, 11.187%. Dispatches fell from 1,310,780 to 390. Every run retired 14,418,200 guest instructions. Unrelated register and memory timing fluctuations are inconclusive.
* Indexed load medians were 5.062%, 99.644%, 99.475%, 3.613%. Combining adjacent compatible register operations separately measured 79.996%, 99.644%, 99.475%, 79.583%. The final full run used 320 bounded reads and no misses.
* Conditional call medians were 2.574%, 100.007%, 99.353%, 1.625%. Dispatcher entries fell from 5,898,620 to 390. The final run used 320 bounded call regions, no misses and the same 16,384,480 guest instructions in both engines. Regressions check stack writes, protections, code invalidation, flags and budget exits.

The 722-form NEON FP regression measured 345.318 ms before the exception fix and 349.879 ms afterward over seven pairs. Ranges overlapped and a speculative fast path was dropped. REP string restart tests reduced emitted bytes from 480 to 464, with no speed gain distinguishable from timing noise.

The five 131,071-round vector loops used byte-identical native and PE objects for both builds. In baseline, candidate, candidate, baseline order the median percentages were

| x64 loop | Before | New | New | Before | JIT blocks before → after |
|---|---:|---:|---:|---:|---:|
| VADDPS registers | 1.394 | 97.313 | 97.343 | 1.168 | 1,310,920 → 540 |
| VFMADD231PS registers | 1.779 | 97.525 | 97.463 | 1.734 | 1,310,930 → 550 |
| VADDPS indexed | 1.063 | 96.941 | 96.430 | 1.059 | 1,310,940 → 560 |
| VFMADD231PS indexed | 1.343 | 97.693 | 97.658 | 1.266 | 1,310,930 → 550 |
| VPADDD indexed | 1.407 | 98.549 | 98.688 | 0.834 | 1,310,750 → 370 |

The specialized loops used 320 bounded entries per kernel with no misses. They keep values in host registers and poll every 4,096 iterations. A vector load requires proof of a fixed base, bounded index, read permission and a pinned 4 KiB page. FP accumulation requires round-to-nearest and masked precision. NaNs, exceptional status, unproven ranges and other rounding modes defer to the general JIT before any speculative changes become visible. The test corpus includes 5,600 seeded inputs, host FP control and status preservation, page guards, unmasked exceptions and budget-limited exits. The code counts general JIT retries separately from interpreter fallback. An earlier timing batch saw one 78.174% median for indexed VADDPS. The repeated isolated run is shown above. These results apply to the stated loop shapes.

### Whole application timing

```sh
python3 -B tests/win64/bench/ripgrep.py build-darwin/transmute-win64
python3 -B tests/win64/bench/ripgrep.py build-darwin/transmute-win64 --lines 65536
```

Both commands require ARM64 `rg` 16.0.0 (revision `669cb4c755`) on PATH or via `--native` and the pinned Windows counterpart. The workload is a single-process file search with identical inputs and an independently determined match count. For each of nine repetitions, a fresh prefix receives the cold JIT run followed by another process using its persistent cache. The interpreter uses a separate invocation. Each has a paired native process and alternates launch order. Median wall times include process launch, loading, search and shutdown. Ratios use the individual paired timings. Peak RSS is the maximum over each group and instruction counts sum its nine guest launches. Small native launch times are noisy. Cache restores alone cannot establish a speedup.

**129,024 bytes, 60 matches**

| Run | ARM64 ms | Windows ms | Native % (min–max) | ARM64 RSS | Windows RSS | Restored median | JIT | Interpreted | Fallback |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| cold | 25.482 | 121.555 | 22.398 (16.715–38.003) | 4423680 | 39043072 | 0 | 20759104 | 0 | 0 |
| warm | 14.136 | 108.981 | 12.858 (10.701–28.775) | 4423680 | 42958848 | 17516 | 20747968 | 0 | 0 |
| interp | 13.576 | 263.865 | 5.095 (4.285–18.036) | 4423680 | 22429696 | 0 | 0 | 20762166 | 0 |

**4,128,768 bytes, 1,886 matches**

| Run | ARM64 ms | Windows ms | Native % (min–max) | ARM64 RSS | Windows RSS | Restored median | JIT | Interpreted | Fallback |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| cold | 25.869 | 629.274 | 4.154 (3.412–9.115) | 4407296 | 39092224 | 0 | 226319341 | 0 | 0 |
| warm | 16.724 | 472.129 | 3.240 (2.313–7.561) | 4423680 | 42958848 | 17517 | 226326147 | 0 | 0 |
| interp | 18.114 | 2467.810 | 0.732 (0.591–1.548) | 4407296 | 26443776 | 0 | 0 | 226328075 | 0 |

With the engine changes committed in `14f0bae8`, the same large search had 1,886 matches and the following nine pairs per mode. The profiles showed substantial time in lookup and dispatch for false candidate prefixes. A separate alternating comparison of the two JIT builds reduced median warm elapsed time from 517.33 to 247.05 ms and dispatches from about 7.51 million to 4.50 million. Wall times were bimodal, so a warm cache is not guaranteed to win on a single launch.

| Mode | Native ms | Windows ms | Median native % (range) | Native peak B | Windows peak B | Restored | JIT | Interpreted | Fallback |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| cold | 30.163 | 279.713 | 9.876 (5.139–21.665) | 4407296 | 34947072 | 0 | 226332838 | 0 | 0 |
| warm | 16.921 | 358.040 | 6.330 (3.903–14.748) | 4423680 | 35061760 | 7834 | 226320263 | 0 | 0 |
| interp | 16.555 | 2188.737 | 0.741 (0.666–1.858) | 4423680 | 26689536 | 0 | 0 | 226320356 | 0 |

### Matched application launches at `3437a35d`

```sh
r=build-darwin/transmute-win64
python3 -B tests/win64/bench/ripgrep.py "$r" --lines 65536 --pairs 9
python3 -B tests/win64/bench/application.py "$r" sqlite --count 4096 --pairs 9
python3 -B tests/win64/bench/application.py "$r" node --count 4096 --pairs 9
```

Every launch includes startup and teardown. Windows and Darwin use the corresponding official releases, whose compiler flags and platform code can differ. The same SQL groups 4,096 generated integers and reports counts, sums and extrema. JavaScript sorts 4,096 objects, then checksums values and original indices. Both are checked against independent Python integer results. Only blocks loaded from a prior process count as disk restores. Initially a cold Node launch incorrectly reported 9,333 restores from its own in-process cache. A new regression distinguishes the two origins. Node has five worker threads in the tested setup and may translate different amounts of generated code. The table reports median times and the median of nine paired ratios with full range, maximum RSS in bytes, median disk restores and total instructions and fallbacks.

| Workload | ARM64 ms | Windows ms | Native % (range) | ARM64 RSS | Windows RSS | Restored | JIT | Interpreted | Fallback |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| ripgrep cold | 25.412 | 312.811 | 10.927 (6.196–19.192) | 4423680 | 35176448 | 0 | 226318561 | 0 | 0 |
| ripgrep warm | 19.219 | 178.633 | 8.779 (4.106–15.988) | 4407296 | 35340288 | 7835 | 226322600 | 0 | 0 |
| ripgrep interp | 17.935 | 2178.602 | 0.822 (0.576–1.237) | 4423680 | 26853376 | 0 | 0 | 226345416 | 0 |
| SQLite cold | 7.857 | 166.665 | 4.827 (2.597–5.767) | 3555328 | 32260096 | 0 | 197843319 | 0 | 0 |
| SQLite warm | 7.727 | 274.158 | 2.956 (2.778–5.103) | 3555328 | 32096256 | 9300 | 197843319 | 0 | 0 |
| SQLite interp | 7.951 | 1974.246 | 0.404 (0.351–0.430) | 3555328 | 23265280 | 0 | 0 | 197843319 | 0 |
| Node cold | 39.910 | 1474.363 | 2.660 (1.893–3.383) | 54099968 | 409616384 | 0 | 1021644775 | 0 | 0 |
| Node warm | 40.787 | 1265.263 | 3.182 (1.841–3.567) | 53968896 | 420020224 | 75381 | 1022031184 | 0 | 0 |
| Node interp | 40.862 | 14318.855 | 0.277 (0.260–0.320) | 54132736 | 302399488 | 0 | 0 | 1062989192 | 0 |

On a larger 16,515,072-byte warm search with 7,543 matches, bounded blocks and the memory lock change reduced the median from 826.94 ms to 564.70 ms in 17 comparisons. Chaining alone produced a noisy 1.036× paired median. Lock-related frames fell from 424 of 1,331 samples to 26 of 1,587 on the 90,832,896-byte search. An experimental last-page inline load passed the checked-memory cases but increased generated code and did not give a reliable gain across all three applications. On the Node workload the median emitted bytes rose from 44.94 MB to 70.87 MB. It remains out of production.

### Flat guest memory at `27bf81a1` and `417bba68`

Guest VA [0, 2^46) is backed at a constant host offset. The space is claimed in 64 GiB chunks only where the guest maps memory. A table holds one byte per 4 KiB guest page with read, write and execute bits.
- **JIT access path:** the JIT emits about 11 inline instructions for a scalar access: a table check, a page-cross check and a register-offset `ldr`/`str`. A miss calls shared trampolines that preserve x1–x15 and NZCV, so cached guest registers stay live across memory operations.
- **C++ fast paths:** C++ reads, writes, fetches, batches, LOCK updates and pair compare-exchange skip the VM lock on direct pages.
- **Checked path:** a clear table byte selects the exact checked path. That path keeps every right, guard, fault, shared view and copy-on-write page.
- **Reservation cost:** Darwin charges a 2^46 reservation linearly, about 60 ms to map and 90 ms to unmap on this M1. An earlier variant spent 0.15 s of system time per process for that reason.
- **Chain limits:** with flat memory a dispatch now runs up to 16,384 instructions or 1,024 hops, up from 256 and 32. Any VM lock taken by a checked access is released between hops.

Inline accesses are plain loads and stores. Those are correct for one guest thread but not under x86 TSO.
- **When ordered mode starts:** `CreateThread`, `_beginthreadex`, thread-pool services and worker start call `Memory::order_accesses()` before a second guest thread can run. The switch is permanent and bumps the code revision.
- **What changes:** translations from then on use LDAPR/STLR, and misaligned operands go to the checked path. Direct C++ copies keep single-copy atomicity for aligned 1, 2, 4 and 8-byte operands and add acquire/release order.
- **What is bypassed:** loop fast paths and persistent words embed plain loads, so ordered mode skips them. Node therefore restores about 12.8k blocks from disk instead of 67k.
- **Regression test:** `win64_m2_tso_order` passes messages with plain stores. With ordering forced off by the measurement-only `TRANSMUTE_TSO=0`, 5 of 5 JIT runs observed stale data. The automatic mode failed 0 of 5.
- **Other switches:** `TRANSMUTE_TSO=1` starts in ordered mode, and `TRANSMUTE_FLAT_MEMORY=0` disables the flat space.
- **Test results:** the full suite passes in default, flat-disabled and merged builds. In forced-TSO mode, only tests that assert loop, call-region and persistent-cache fast paths fail, and every program output still matches.

The baseline is the staged release build of `799dcf04`, which has the same runtime as `d4bd8f9a` apart from thread control. Runs alternated baseline and candidate. Each sample is a complete process launch on a warm prefix and a warm translation cache. The values are medians.

| Workload | Pairs | Baseline ms | Flat ms | Speedup | Fallback |
|---|---:|---:|---:|---:|---:|
| ripgrep 16,515,072 B, 7,543 matches | 7 | 301.6 | 163.2 | 1.85× | 0 |
| ripgrep 99,090,432 B, 45,258 matches | 7 | 1587.3 | 685.4 | 2.32× | 0 |
| ripgrep launch benchmark, 65,536 lines (before longer chains) | 9 | 119.0 | 93.6 | 1.27× | 0 |
| SQLite warm (single-threaded, plain mode) | 7 | 88.5 | 62.7 | 1.41× | 0 |
| SQLite cold | 7 | 110.0 | 83.5 | 1.32× | 0 |
| Node warm (worker threads, ordered mode) | 7 | 1061.8 | 672.5 | 1.58× | 0 |
| Node cold | 7 | 1150.7 | 719.5 | 1.60× | 0 |
| Node interpreter | 7 | 18182.7 | 4119.9 | 4.41× | 0 |

On the 16.5 MB search, native ARM64 ripgrep takes 18.3 ms, so translated ripgrep now runs at about 11% of native speed. The previous figure was about 6%. Before the flat change, a profile put about half of the samples in the C++ memory path. Lowering vector memory operands inline is the next obvious step, because they still go through `vector_io`. Another option is to persist ordered translations under their own key.

## Desktop application survey (`feat/app-compat`)

A second batch of unmodified GUI and .NET programs lives in the ignored `artifacts/win64/survey2` and `artifacts/win64/census` directories: PuTTY, Everything, SumatraPDF, WinMerge, Double Commander, KeePass, nuget, PowerShell 7, Notepad++, VLC, Audacity, KeePassXC, Neovim, AutoHotkey, Godot and others. Two scratch tools drive the work:

- `scripts/win64/import-census.py` ranks the imports that bind to an unimplemented service ("missing") by the number of programs that use them. A missing import loads and traps only when called.
- A related check lists system DLLs imported as "external" (unknown) but not shipped with the program. These fail at load time and block the whole program, so they come first.

Changes on this branch, each with a guest fixture under `tests/win64/compat` (`compat_kernel`, `compat_shell`, `compat_fiber`, `compat_security`, `compat_extra`) run in both engines:

| Area | Change |
|---|---|
| Loader | IL-only AnyCPU PE32 images widen to PE32+. Empty TLS templates are accepted. Built-in system modules carry a synthetic `VS_VERSIONINFO` resource (comctl32 reports 6.10, others 10.0.19041), because LCL checks uxtheme's version with `FindResource` |
| Imports | `mpr`, `winscard`, `hid`, `urlmon`, `uiautomationcore`, `oledlg`, `msvcp140_1`, `dsound`, `usp10` (names only then), `sspicli` and `wsock32` are system DLLs. WSOCK32 imports route to WS2_32; ordinals 10–12 are permuted between the two DLLs. API sets `security`, `eventing`, `service`, `ntuser`, `gdi`, `shcore` and `downlevel-*` resolve to their host DLLs |
| kernel32 | INI profiles, atoms, fibers, `TerminateThread`, `SearchPath`, `EnumResource*`, same-process `Read/WriteProcessMemory`, volume enumeration, activation contexts, `SetThreadLocale`, `FoldString` (via CFStringNormalize), heap queries; privileged calls fail with 1314 or 5 |
| advapi32 | SIDs, ACLs, `SetEntriesInAcl`, descriptors, SDDL in both directions, `LookupAccountSid/Name`, `Get/SetNamedSecurityInfo`, token user and groups. All guest objects belong to one account, `TRANSMUTE\Transmute`. File descriptors persist per path for the process and never change host permissions. Named pipes accept a well-formed descriptor |
| shell | `ShellExecute(Ex)` inside the guest only, `SHFileOperation`, Path helpers, shlwapi registry helpers (`SHGetValue`, `SHSetValue`, `SHDeleteKey`, `SHRegGetUSValue`, …), `StrCmpLogicalW`, `UrlIs` |
| Other | mpr reports no network provider; winscard reports that the Smart Card service is not running; hid has no devices; UI Automation has no listening client; MD5/SHA-1 for CNG and CAPI hashes; `SysReAllocString(Len)` |

Where the programs now stop (first failure only):

- PuTTY reaches its configuration dialog and closes cleanly. Everything starts, paints and closes.
- SumatraPDF and WinMerge need `gdiplus.dll` (the GUI worker's branch).
- AutoHotkey needs `user32!GetQueueStatus`. KeePassXC needs `ucrtbase!getenv_s` (the CRT worker's branch).
- Double Commander passes its security, pipe and version checks. It then stops in Free Pascal's SEH local unwind: `RtlUnwindEx` with a null exception record ends in a jump to address 0. No fixture covers FPC exceptions yet.
- KeePass and nuget are signed .NET Framework programs that the small IL engine refuses. PowerShell 7 is CoreCLR (separate branch).

### Application blockers (`feat/app-blockers`)

`tests/win64/corpus/apps.py RUNNER PREFIX [NAME...]` runs the survey programs from a scratch prefix. GUI programs run offscreen and the close event script shuts them. It prints one JSON line per program with the exit status, the first unimplemented service, fault or `GetProcAddress` miss, and the window, paint and present counts. `scripts/win64/fetch-survey.sh` gains twelve programs, each pinned by SHA-256:

- pandoc 3.6
- MinGit 2.47.1
- ninja 1.12.1
- CMake 3.31.2
- gh 2.63.2
- Hugo 0.140.2
- Graphviz 12.2.1
- embeddable Python 3.13.1
- Notepad4
- MPC-HC 2.3.7
- DB Browser for SQLite 3.13.1
- Ditto 3.24

The fixtures for these changes are `compat_apps`, `m3_foreign_unwind` and the GNU/UPX cases in `pe_tests`.

| Area | Change |
|---|---|
| Loader | `.pdata` accepts GNU ld's zero-length entries anywhere in the table (VLC's `libvlccore.dll`). An exception directory in zero-filled space (UPX0 in `rufus.exe`) is recorded unchecked, because the unwinder validates each entry when it reads it |
| SEH | `RtlUnwindEx` applies a `STATUS_LONGJUMP` record's jump buffer only when it validates. LuaJIT passes a CONTEXT there, so nvim's `pcall` now works. When a language or termination handler calls `ExitProcess` during dispatch or unwind, the native frames are left at once (Free Pascal's `halt` inside an exception handler) |
| Memory | Reservations larger than the 1 TiB window (GHC's 1 TiB + 1 MiB heap in pandoc) come from a second range at 0x1000'0000'0000 |
| Files | `NUL`, `nul.txt` and `\\.\NUL` open the host `/dev/null` (MinGit) |
| CRT | `__p__acmdln`/`__p__wcmdln`, `_pgmptr`/`_wpgmptr`, `wcstok`, `_(w)splitpath(_s)`, `_(w)makepath_s`, `abs`/`labs`/`llabs`, `_ismbblead`/`_ismbbtrail`, `_strcmpi`, msvcrt's legacy `swprintf`, and the `%Ts`/`%Tc` printf modifiers (MFC's satellite DLL lookup in Ditto) |
| API sets, kernel32 | The address waits bind through `api-ms-win-core-synch` to KernelBase only, so VLC keeps its Vista path. KernelBase imports that only advapi32 implements fall back to it. `CancelSynchronousIo` and `CreateSymbolicLink` return their documented failures. DLL detach after `exit()` can still take locks |
| shell, shlwapi | `StrChr`/`StrStrI`/`StrTrim`/`StrCatBuff`/`StrFormatByteSize`/`StrRetToBuf`, the remaining `Path*` helpers, and `UrlEscape`/`UrlUnescape` live in `shell_strings.cpp`. `SHGetFileInfo("", SHGFI_SYSICONINDEX)` returns the system image list (Lazarus). `SHAppBarMessage` reports no taskbar. Undecorated ANSI aliases are added |
| Other services | `app_services.cpp` adds rpcrt4 UUIDs, `MiniDumpWriteDump` (fails), `CoLockObjectExternal`, `CoRegisterMessageFilter`, WTS notifications, `NtQueryObject` basic and name classes, the netapi32 workgroup, `CryptQueryObject` (no signed content), `IsTextUnicode`, and ktmw32 transactions (registry changes apply immediately) |
| user32, gdi32, comctl32 | Thread hook types, the up-down control and `CreateUpDownControl`, and `DrawAnimatedRects`. DIB readers and `CreateDIBSection` accept BITMAPV4/V5 headers and 32 bpp `BI_BITFIELDS` equal to BI_RGB (SDL cursors) |

Brief items that were already fixed on `main` when this branch started: `SetThreadLocale`, `WNetConnectionDialog1A`, `WNetGetUniversalNameW`, `strtoimax`, `DirectInput8Create`, and WSOCK32 ordinals 4 and 111.

Results at the head of the branch. "Before" is the first blocker on `main` at `dfbd1272`.

| Program | Before | Now |
|---|---|---|
| WinMerge | `SetThreadLocale` | `oleaut32!LoadTypeLib` (activation and COM worker) |
| Double Commander | `WNetConnectionDialog1A` | 6 windows, 3 paints, then `SHGetDesktopFolder` (COM worker) |
| KeePassXC, keepassxc-cli | `WNetGetUniversalNameW` | exit 0 |
| Audacity 3.7.1 | WSOCK32 #4 | exit 0, 184 windows (no longer true at `c0f79b1b`; see [Survey sweep](#survey-sweep)) |
| AutoHotkey | WSOCK32 #111 | runs the script; exit code 7 is the script's own |
| VLC 3.0.21 (`-I dummy`, `--version`) | `.pdata` rejected | exit 0 |
| Neovim (`--headless +qa`, `--version`, `-l` with pcall and JSON) | `strtoimax` | exit 0 |
| Everything | stays in the tray | same (expected) |
| PuTTY, SumatraPDF | exit 0 | exit 0 (35 and 29 windows) |
| rufus | load failure (`.pdata`) | its UPX stub needs about 47 missing imports (setupapi `CM_*`, volume mount points, `CryptMsg*`, `SetWinEventHook`); exit 0x50000. On `feat/kernel-jobs` every import binds, the elevation and signature checks pass, and the main dialog fails only because `Riched20` is missing (see below) |
| pandoc (`--version`, Markdown to HTML) | new | exit 0 |
| MinGit (`--version`, `init`, `status`) | new | exit 0 |
| ninja, CMake, gh, Hugo, Python 3.13, sqlite3 | new | exit 0 |
| Graphviz `dot` | new | exit 3: Pango's `IDWriteGdiInterop` is E_NOTIMPL (`gui/dwrite.mm`) |
| Notepad4 | new | exit 0, 6 windows, 4 paints |
| Notepad++ | new | exit 0, 45 windows |
| MPC-HC | new | `Direct3DCreate9Ex` (graphics worker) |
| DB Browser for SQLite | new | Qt's worker-thread event dispatcher creates a window, which failed with 1444 because the GUI was single-threaded; see [Win32 GUI threads](#win32-gui-threads-featgui-threads) |
| Ditto | new | `QueryActCtxW` (activation context worker) |

After merging with the Win32 core and Direct3D 9 work, the programs that waited on those moved on: WinMerge still stops at `oleaut32!LoadTypeLib`; Double Commander (6 windows, 3 paints) now stops at `shell32!SHGetFolderLocation`; Ditto at `oleaut32` ordinal 184; MPC-HC gets past `Direct3DCreate9Ex` and stops at `gdi32!GetTextCharsetInfo`. git, ninja, gh, Hugo, Python 3.13, CMake, pandoc and Notepad4 still exit 0. The first three have since moved on; see [OLE Automation, structured storage and the shell namespace](#ole-automation-structured-storage-and-the-shell-namespace-featcom-typelib).

Games, from `artifacts/win64/games/run/P/Apps` cloned into a scratch prefix:

- **Godot 4.3 GL:** exit 0, 2 presents.
- **Godot's console wrapper:** was exit 255 because `SetInformationJobObject(JobObjectAssociateCompletionPortInformation)` failed with 50. On `feat/kernel-jobs` it runs its child and exits 0 (`--headless --version` prints `4.3.stable.official.77dcf97d8`).
- **Chocolate Doom:** libgomp and `_ismbblead` load. It reaches the game loop, but SDL's renderer reports a 0×0 texture limit (Direct3D 9). The close event opens its quit prompt.
- **GZDoom:** "Could not load riched20.dll". There is no RichEdit control. (Fixed on `feat/richedit-gdi`, below.)
- **DDNet:**
  - The default private network refused its 0.0.0.0 UDP bind (`loopback.cpp`), so DDNet reported that it could not open the network client. Since `feat/kernel-jobs` the bind succeeds: DDNet opens its IPv4 client sockets, creates a Vulkan 1.1 context and enters its main loop; master-server lookups fail as they should offline.
  - With `--network host` it creates a Vulkan context and stops at `vkGetPhysicalDeviceSurfaceSupportKHR` (graphics worker).

### RichEdit, GDI paths and DirectWrite interop (`feat/richedit-gdi`)

GUI-side gaps that real programs reached, each with an owned fixture run in both engines by `surface.py` (`win64_gui_richedit`, `win64_gui_gdipaths`, `win64_gui_dwinterop`):

| Area | Change |
|---|---|
| RichEdit | `riched20.dll` (RichEdit20W/A), `msftedit.dll` (RICHEDIT50W) and `riched32.dll` (RichEdit 1.0) are system DLLs; loading one registers its classes (`Gui::library_loaded`). `gui/richedit*.{hpp,cpp}` keep UTF-16 text with per-character CHARFORMAT2 and per-paragraph PARAFORMAT2 runs, multi-level undo/redo, find, word breaks and URL detection, and paint onto the window surface. Messages: the EM_* text, selection, line, scroll, limit, option and format messages, EM_STREAMIN/OUT for plain text and RTF (reader and writer written from the RTF 1.9.1 specification), EM_GET/SETTEXTEX, EM_SETEVENTMASK with EN_CHANGE, EN_UPDATE, EN_SELCHANGE, EN_MAXTEXT, EN_MSGFILTER, EN_REQUESTRESIZE and EN_LINK. RichEdit 1.0 keeps CR LF; 2.0 and later store CR and report CR LF. richedit.h packs its structures to 4 bytes, so `EDITSTREAM.pfnCallback` is at offset 12 |
| GDI paths | `gui/gdi_paths.hpp`: BeginPath, EndPath, AbortPath, CloseFigure, StrokePath, FillPath, StrokeAndFillPath, PathToRegion, GetPath, FlattenPath, WidenPath, SelectClipPath, PolyDraw, AngleArc and the miter limit. Drawing calls inside a bracket record figures in logical coordinates; output reuses the existing pens, brushes, regions and clipping |
| gdi32 text and misc | `gui/gdi_text_info.hpp`: GetTextCharsetInfo, GetTextCharset, GetFontLanguageInfo, GetFontUnicodeRanges, GetKerningPairs, GetGlyphIndices, GetTextExtent(Ex)PointI, CreateFontIndirectEx and related state. `gui/gdi_extras.hpp`: LineDDA, SetPixelV, ResetDC, FixBrushOrgEx, CreateScalableFontResource (fails: no font resources are installed). GetCharABCWidthsA/GetCharWidthA reject ranges above 0xff (ANSI is UTF-8) |
| DirectWrite | `gui/dwrite_interop.{hpp,mm}`: GetGdiInterop, GetSystemFontCollection and rendering parameters; IDWriteGdiInterop (CreateFontFromLOGFONT, ConvertFontToLOGFONT, ConvertFontFaceToLOGFONT, CreateFontFaceFromHdc, CreateBitmapRenderTarget), IDWriteFont, IDWriteFontFace, IDWriteFontFamily/List, IDWriteFontCollection over the host families, IDWriteLocalizedStrings, and IDWriteBitmapRenderTarget, whose DrawGlyphRun blends host glyph coverage into its DIB section. Faces resolve like GDI's. Font files and tables stay on the host: GetFiles reports none and TryGetFontTable reports every table missing |
| MPC-HC's path | shell32 `SHGetMalloc`; WH_CBT hooks receive HCBT_CREATEWND (MFC attaches `CFrameWnd` there; other CBT codes are not delivered); uxtheme `GetThemeSys*`, buffered paint and theme queries answer as classic mode |
| GZDoom's path | kernel32 `GetConsoleProcessList` reports no console (error 6) |

Programs, before → after this branch:

- **GZDoom (`gzdoom-gl`):** "Could not load riched20.dll" → its RichEdit startup console works, it initializes OpenGL 4.1 (Metal), loads Freedoom and draws the title screen (over 1,000 GL frames in 60 s). The corpus run's scripted close then exits it with code 0.
- **Graphviz `dot -Tsvg`:** exit 3 (`GetGdiInterop` E_NOTIMPL) → exit 0 with a correct SVG layout; Pango measures text through the interop (a 28-character label widens its node to rx 125). Pango warns that cairo cannot create a scaled font, because no font file is exposed; SVG output does not need one.
- **MPC-HC:** `gdi32!GetTextCharsetInfo` → past `SHGetMalloc`, the CBT hook and uxtheme; it creates over 100 windows and reaches its message loop, then idled behind a hidden modal dialog. It exits 0 since [`feat/gui-apps`](#desktop-programs-featgui-apps).

Wine units for the DLLs involved (baseline before → after): riched32 `editor` failed 520/806 → 224/828; riched20 `editor`, `richole`, `txtsrv` crash → crash (see the gaps below); msftedit `richole` failed 2/2 → crash; gdi32 `path` missing BeginPath → 825/1,975 failed; `dc` missing GetMiterLimit → 1,144/1,645; `brush` missing FixBrushOrgEx → 566/699; `font` missing GetGlyphIndicesW → 1,775/74,658; `metafile` missing BeginPath → crash in the test; `dib` missing SetBoundsRect → crash in the test; `mapping`, `palette`, `pen` unchanged; `clipping` still stops at SetMetaRgn and `icm` at GetICMProfileA; gdiplus `font` missing GetTextCharset → 152/610; dwrite `analyzer`, `font`, `layout` crash at start, as before.

Gaps at the time (the [next section](#gdi-directwrite-direct2d-gdi-and-richedit-rebuilt-featgdi-dwrite-crashes) closes most of them):

- **ITextServices, ITextDocument and IRichEditOle.** `CreateTextServices` returns E_NOTIMPL and EM_GETOLEINTERFACE returns no interface, so Wine's `riched20:richole`, `riched20:txtsrv` and `msftedit:richole` crash in the test program. Embedded objects, tables, bullets/numbering layout, and IME composition are not modelled; the clipboard messages do nothing.
- DirectWrite: no glyph outlines (`GetGlyphRunOutline`), custom collections, font files or loaders, text analyzer, or IDWriteFactory1+ interfaces; render-target transforms other than uniform scale draw unrotated glyphs.
- GDI paths: WidenPath approximates joins and caps with a square per segment; Wine's `gdi32:path` runs 1,975 checks with 825 failures, mostly exact point lists.

### GDI, DirectWrite, Direct2D, GDI+ and RichEdit rebuilt (`feat/gdi-dwrite-crashes`)

The first versions of these libraries covered what single programs called. They are now built from the published models, and measured with Wine's unit tests. This section replaces the DirectWrite row and the gap list of the section above.

| Area | Where | What it does |
|---|---|---|
| RichEdit objects | `gui/richedit_com`, `richedit_tom`, `richedit_host`, `richedit_typelib` | `EM_GETOLEINTERFACE` with IRichEditOle, the Text Object Model (ITextDocument, ITextRange, ITextSelection, ITextFont, ITextPara) with its type library, and `CreateTextServices` with ITextServices over a guest ITextHost |
| GDI drawing | `gdi_mapping.hpp`, `gdi_shapes.hpp`, `gdi_figures.hpp`, `gdi_drawing.hpp`, `dib.cpp`, `regions.hpp` | Exact pixels for lines, curves, fills and blits; world transforms and every mapping mode; paths; DIB formats, palettes and stretch modes; banded regions, meta regions |
| Contexts | `gui.cpp` | CS_OWNDC contexts persist, any thread may free a window DC, `GetDeviceCaps` describes the display consistently |
| GDI text | `gdi_text.cpp`, `fonts.mm`, `font_tables.mm`, `sfnt.hpp` | Font matching by family, charset and weight over real host families; `AddFontResourceEx`, `AddFontMemResourceEx` and guest font files; outlines and metrics |
| DirectWrite | `dwrite*.cpp`, `dwrite_design.mm` | Text analyzer, layout, typography, inline objects, font sets, collections and custom loaders, font faces and glyph outlines, rendering parameters, GDI interop, and the later factory interfaces that programs query |
| Direct2D | `d2d*.cpp` | Factory, device and device contexts, geometries (combine, widen, outline, tessellate, compare), brushes, layers, bitmaps, WIC, DC, HWND and DXGI targets, over a rasterizer of its own |
| GDI+ | `gdiplus*.cpp` | Typed objects, matrices, paths, regions, pens and brushes, images and codecs, and text |
| Uniscribe | `uniscribe.cpp`, `uniscribe_items.cpp` | 37 `Script*` exports of `usp10.dll`: itemizing, bidirectional order, shaping, placement, justification, caret positions and the string functions |

Rules for later work:

- **Host fonts stay hidden.** `IDWriteFontFace::GetFiles` reports no file for a host font. `TryGetFontTable` and `GetFontData` answer the tables that text shapers read (`cmap`, `head`, `hhea`, `hmtx`, `maxp`, `name`, `OS/2`, `post`) from tables that `font_tables.mm` writes itself, using measured metrics. The outlines, layout tables and the file are not available. Fonts that the guest supplies work in full, files and tables included.
- **Locks.** The order is Direct2D, DirectWrite, USER. GDI+ and Uniscribe take USER after their own lock. `dwrite::Hold` is released around guest callbacks in the same way as the USER lock.
- **Routes.** `Drawing` in `enum Route` takes a GDI name straight to its owner. `dwrite.dll`, `d2d1.dll`, `gdiplus.dll` and `usp10.dll` are chosen by library.
- **ANSI text.** Decode text from the guest with `acp::decode`. `utf16()` throws on invalid UTF-8, and that ends the process: one byte of a legacy code page in `ExtTextOutA` used to do so. The text of USER32 classes, menus and controls follows the same rule (`message_acp.c`).

Fixtures, each run in both engines: `gdicore`, `gditext`, `owndc`, `canvas`, `dwguest`, `uniscribe` and `richedit_com` are new. Eight older fixtures had expectations changed. The evidence for each, with lines from Wine 11.0's `dlls/*/tests`:

- **`gdiplus`:** loading a missing file gives OutOfMemory instead of Win32Error (`gdiplus/tests/image.c:545`), and there are five encoders instead of three (Microsoft, "Using Image Encoders and Decoders": BMP, GIF, JPEG, PNG, TIFF).
- **`textmetrics`:** `ModifyWorldTransform` fails without GM_ADVANCED (Microsoft's page for it; `gdi32/tests/mapping.c:95` for `SetWorldTransform`). `GetFontData` answers `head` with 54 bytes and its magic number (OpenType `head`). That a host font has no `glyf` table and no file is our policy, not Windows behaviour.
- **`dwinterop`:** a host face has `cmap` and `hmtx` tables that agree with its methods (`dwrite/tests/font.c:4787` reads `cmap`; OpenType for the formats). The refused `glyf` is again our policy.
- **`dwrite`:** any factory type other than SHARED is isolated (`dwrite/tests/font.c:3547`, `3580`). Locale names are stored in lower case (`layout.c:2901-2907`). The text format of a layout is an interface of its own (`layout.c:1356-1359`). Of CR LF only the LF cluster is a new line (`layout.c:2717` onwards).
- **`geometry`:** `ComputeArea` depends on the tolerance, and a huge one leaves the square through four points (`d2d1/tests/d2d1.c:16683-16692`).
- **`d2d`:** a brush of another factory gives WRONG_FACTORY, as shared bitmaps do (`d2d1.c:5547`). That DC targets of one factory take each other's brushes is **an inference, without direct evidence**: `d2d1.c:5550` shows only that two WIC targets of one factory share bitmaps, and Microsoft's "Resources Overview" promises sharing for explicit hardware, same-device DXGI and compatible targets, not for default ones. The old expectation was WRONG_RESOURCE_DOMAIN. The present one accepts more programs.
- **`bitmaps`:** `DeleteDC` succeeds on a DC from `GetDC` (`gdi32/tests/dc.c:826`). `AlphaBlend` with a constant alpha also blends the alpha channel (Microsoft, BLENDFUNCTION: "Dst.Alpha = Src.Alpha * (SCA/255.0) + ..."). One row of a top-down DIB starts from the other end, so the test now moves both rows (`gdi32/tests/bitmap.c:4664-4700`).
- **`compat_apps`:** BI_BITFIELDS masks may overlap but not be zero (`gdi32/tests/bitmap.c:1104-1121`).

Wine units, failed/executed. "Before" is `f986f6da`. Each result comes from running that unit; the baseline file has not been refreshed. The numbers are from the merge with the GUI work (`f139fd42` and its follow-ups), where the full CTest run passed: 471 tests, none failed, `win64_csharp_sharpzip` skipped.

| Unit | Before | After |
|---|---|---|
| gdi32 `bitmap` | crash | 108/1,546,328 |
| gdi32 `brush` | 566/699 | 2/699 |
| gdi32 `clipping` | stops at SetMetaRgn | clean |
| gdi32 `dc` | 1,142/1,645 | 1,076/1,646 |
| gdi32 `dib` | crash | 1,578/2,369,757 |
| gdi32 `font` | 1,775/74,658 | 85/120,568 |
| gdi32 `gdiobj` | crash | stops at GetColorSpace |
| gdi32 `icm` | stops at EnumICMProfilesA | stops at SetICMProfileA |
| gdi32 `mapping` | 27/124 | clean |
| gdi32 `metafile` | crash | stops at EnumMetaFile |
| gdi32 `palette` | 535/1,618 | 530/1,618 |
| gdi32 `path` | 825/1,975 | clean |
| gdi32 `pen` | 112/522 | clean |
| riched20 `editor` | crash | 3/10,684 |
| riched20 `richole` | crash | 1,828/183,120 |
| riched20 `txtsrv` | crash | clean |
| riched32 `editor` | 224/828 (on `feat/richedit-gdi`) | clean |
| msftedit `richole` | crash | clean |
| dwrite `analyzer` | crash | clean |
| dwrite `layout` | crash | 1/11,316 |
| dwrite `font` | crash | 1,708 failed, then crashes in the in-memory loader test (check 9,187) |
| gdiplus `brush`, `region` | crash | clean |
| gdiplus `matrix`, `pathiterator`, `pen`, `stringformat` | 7, 211, 146, 52 failed | clean |
| gdiplus `customlinecap` | crash | 2/123 |
| gdiplus `font` | 152/610 | 4/779 |
| gdiplus `graphics` | stops at GdipDrawImageFX | 3/5,676 |
| gdiplus `graphicspath` | 377/874 | 233/1,115 |
| gdiplus `image` | crash | about 139 failed, then crashes in `test_createfromwmf` |
| gdiplus `metafile` | 193/281 | 187/284 |
| usp10 `usp10` | stops at ScriptItemize | stops at kernel32 `EnumLanguageGroupLocalesA`; 1/13,652 with that import redirected |
| user32 `dce` | 75/212 | 60/212 |
| d2d1 `d2d1` | does not load | does not load (`d3d10_1.dll`, `D3DCompile`); 11/12,071 with a private Direct3D stand-in |

Programs, with `apps.py`:

| Program | Before | After |
|---|---|---|
| WinMerge | "Win32 GUI handle limit reached" | exit 0 |
| Double Commander | unconsumed close | exit 0 |
| MPC-HC, Ditto | timeout | exit 0 (the merge of `feat/app-compat` contributes here) |
| Graphviz `dot -Tpng` | no glyphs, "cannot create a cairo scaled font" | text is drawn |
| SciTE 5.7.0 with GDI (new) | unconsumed close | exit 0 |
| SciTE 5.7.0 with DirectWrite and Direct2D (new) | unconsumed close | exit 0 |
| JPEGView 1.3.46 (new) | stops in its modal dialog | exit 0, 47 paints (the GUI work's modal loop) |
| DB Browser for SQLite, SumatraPDF, Notepad++, Notepad4, PuTTY, qView | exit 0 | exit 0 |
| GZDoom (OpenGL) | exit 0 | exit 0 |
| OpenTTD (`-v win32`, GDI) | stops at `ImmGetProperty` | generates a world, draws it and exits 0 |

Not done:

- **GDI:** bounds accumulation, colour spaces and ICM profiles, gamma ramps other than identity, bitmap `.fon` fonts, vertical `@` families, and playback of EMF and WMF records.
- **DirectWrite:** vertical layout, kashida, WOFF, the HTTP loader.
- **Direct2D:** effects, command lists, metafiles, colour contexts, sRGB and float formats, ID2D1Multithread. Compositing covers source-over, plus and copy.
- **GDI+:** metafiles, vertical driver strings, the output channel, and effects other than Blur, ColorMatrix and ColorLUT. These calls fail with NotImplemented.
- **Uniscribe:** `ScriptSubstituteSingleGlyph`, `ScriptPositionSingleGlyph` and `ScriptGetFontAlternateGlyphs`. Digit substitution uses a built-in table, not the user's locale settings.
- **NetworkListManager:** a truthful version needs network and connection objects, enumerators and connection points. DB Browser for SQLite only shows a warning without it.

Found in other areas:

- **Double Commander** sometimes ends with 217 on a loaded machine: a null read in its own code while it shuts down, after a close that arrives as soon as its window is shown. It happened in 4 of 28 runs here and in 1 of 28 on `d915e088`, which has none of this work. Alone it passed 6 of 6.
- **CopyQ** sometimes started with every child process ending with 1. A pipe server that was just starting could be taken for one that had ended; fixed on `feat/core-gaps`, 80 of 80 runs pass.
- **OpenTTD with OpenGL** (`-v win32-opengl`) ends with a message box: `wglMakeCurrent` fails with error 8 on its probe window, whose client area is empty, so it never finds `wglCreateContextAttribsARB`. The corpus case `openttd-gl` used to pass `win32:opengl`, which selects the GDI driver, so it had never tested OpenGL.

## Win32 GUI threads (`feat/gui-threads`)

USER32 now follows the Windows threading model, so a Qt application's worker threads can create windows (Qt's event dispatcher creates a message-only window in every thread that runs an event loop). Before this branch, any `CreateWindowEx` call off the first GUI thread failed with 1444.

### Design

- **One USER lock.** A recursive lock in `gui.cpp` (`UserLock`) serializes every window, queue and GDI structure, as the Windows USER lock does. `Call::callback` releases it through a thread-local `Callout` whenever guest code runs (window procedures, hooks, timer and send callbacks), and `Unlocked` releases it around every host wait. A guest thread never blocks while holding it. Code that already tolerated re-entrancy across a window procedure therefore also tolerates other threads changing state during that call.
- **Queues.**
  - Each guest thread gets a `ThreadQueue` the first time it uses USER or GDI. A queue holds posted messages, incoming sent messages, `SendMessageCallback` replies, the stack of messages being received, the `GetQueueStatus` flags, the message time, the `AttachThreadInput` partner and the thread hooks.
  - A window belongs to the thread that created it. `GetWindowThreadProcessId` reports that thread. `DestroyWindow` from another thread fails with 5.
  - `PostMessage`, `PostThreadMessage` and timers target the owner's queue. `SetTimer` on another thread's window creates a timer that fires in the window's thread.
  - `WM_PAINT` is synthesized only for windows of the retrieving thread.
- **Sent messages.**
  - A message sent to a window of another thread becomes a `Transfer` (send, notify or callback) on the owner's `incoming` list. The owner delivers it only inside `GetMessage`, `PeekMessage`, `MsgWaitForMultipleObjects(Ex)`, `WaitMessage` or its own `SendMessage` calls. So nested and re-entrant cross-thread sends work, and a thread blocked in `SendMessage` still answers messages sent to it.
  - `SendMessageTimeout` gives up after its timeout. A late reply is discarded. No receiver is ever reported hung, so `SMTO_NOTIMEOUTIFNOTHUNG` waits without a limit. `SMTO_BLOCK` stops the sender from answering other sends while it waits.
  - `ReplyMessage` answers early. `InSendMessage(Ex)` reports `ISMEX_SEND`, `ISMEX_NOTIFY`, `ISMEX_CALLBACK` and `ISMEX_REPLIED`. A transfer whose receiver exits completes as failed.
  - Same-thread sends still call the window procedure directly.
  - Messages that carry pointers which cannot cross threads fail with 1159 when posted or notified (`acp::sync_only`), as on Windows.
- **Input state.**
  - Focus, capture and activation messages (`WM_SETFOCUS`, `WM_KILLFOCUS`, `WM_ACTIVATE`, `WM_CAPTURECHANGED`, …) go to another thread's windows as notifications. They never wait across queues, which avoids the deadlock of two threads each waiting for the other's reply.
  - `GetFocus`, `GetCapture` and `GetActiveWindow` return 0 unless the window belongs to the calling thread or an attached one. `SetFocus` and `SetActiveWindow` fail for such windows.
  - Showing a top-level window with an activating `SW_` command, or creating one with `WS_VISIBLE`, activates it unless it is `WS_EX_NOACTIVATE`.
  - Each queue has its own active, focus and capture window. `AttachThreadInput` makes two queues share them.
- **Thread exit.** When a guest thread exits, its windows are destroyed in that thread. Following Windows, they get `WM_NCDESTROY` but not `WM_DESTROY`, and a visible child invalidates its parent in the parent's thread. Its timers, hooks and queue are freed, and pending transfers to it complete as failed.
- **AppKit stays on the main thread.**
  - Only the host main thread touches AppKit. When it waits for input it runs the offscreen event loop (`offscreen::receive`). Other threads wait on their queue's condition variable.
  - Surfaces created off the main thread are CoreGraphics bitmaps only. AppKit objects that must be released from another thread are handed to the main queue with `dispatch_async`. Nothing ever waits synchronously on the main thread, so there is no lock-order inversion with AppKit.
  - Windows stay offscreen and hidden as before.
- **Event scripts.**
  - A scripted action goes to the queue of the thread that owns its target.
  - When `main` is disabled by a modal dialog, the target falls through to its newest enabled owned popup (KeePassXC's first-run "check for updates" box, for example).
  - After a scripted `WM_CLOSE`, the next action waits up to 1 s for the target thread to block idle, so two closes are not delivered back to back before the first one's message box exists.

### Fixture

`win64_gui_threads` (`tests/win64/gui/threads.c`) runs in both engines. It covers:

- a worker that creates windows, and their reported owner;
- cross-thread `DestroyWindow` failing;
- cross-thread, nested and re-entrant `SendMessage`;
- `ReplyMessage` and `InSendMessage(Ex)`;
- `SendMessageTimeout` timing out on a busy thread;
- `SendNotifyMessage` and `SendMessageCallback`;
- `PostThreadMessage`;
- per-thread timers, including `SetTimer` on another thread's window;
- message-only windows created and used from both threads;
- a thread that exits while it owns windows (`WM_NCDESTROY` only, in the exiting thread).

It passed 12 of 12 repeats, at about 0.7 s each.

### Qt applications

Measured with `tests/win64/corpus/apps.py` against a runner built from `c0f79b1b` ("before") and this branch ("now"). DB Browser and KeePassXC now close through `main close` twice, because their first close only dismisses a startup message box.

| Program | Before | Now |
|---|---|---|
| DB Browser for SQLite 3.13.1 (Qt 5) | status 125: two script messages unconsumed, abort `0x40000015`, 0 windows | exit 0, 7 windows, 2 paints. Its Qt warnings box still reports `IDWriteGdiInterop` E_NOTIMPL and the `NetworkListManager` class not registered |
| KeePassXC 2.7.9 (Qt 5) | exit 0, but only 1 window and 1 paint (stuck behind its modal first-run box) | exit 0, 5 windows, 3 paints; `keepassxc-cli` exit 0 |
| VLC 3.0.21 with the Qt interface (`--no-qt-privacy-ask --no-video`) | exit 3, "no suitable interface module", 0 windows | exit 0, 5 windows, 1 paint |
| qView 7.1 (Qt 6, new) | unresolved `d3d12.dll` | `msvcp140_1!_Aligned_get_default_resource` (`std::pmr`; MSVC runtime owner) |
| Flameshot 15.0.0 (Qt 6, new) | unresolved `AUTHZ.dll` | 1 window, then the same `msvcp140_1` function |
| CopyQ 17.0.0 (Qt 6, new) | unresolved `AUTHZ.dll` | loader: "fixed PE base collision for icuuc.dll" |

`authz.dll`, `imagehlp.dll` and `d3d12.dll` are now known system libraries, so imports from them resolve export by export. `--d3d vkd3d` still replaces `d3d12`. Other imports that the Qt 6 programs miss include `SystemParametersInfoForDpi`, `dnsapi`, `CreateFile2`, `GetCurrentPackageFullName` and `HeapWalk`. `fetch-survey.sh` pins the three new programs by SHA-256.

Smaller fixes made along the way:

- WinHTTP reports a direct (no proxy) configuration.
- `CreateDC` accepts the adapter name `\\.\DISPLAY1` as a driver, which Qt uses for monitor data.
- `GetICMProfile` fails with 2 (no profile), which SDL2 calls once `CreateDC` works.
- `ImmDisableIME` succeeds.
- `SB_CTL` scroll bar functions send `SBM_*` messages.
- `Get/PeekMessage` with a null `MSG` fail with 998.
- `SetCoalescableTimer` behaves as `SetTimer`, and a process is limited to 10000 timers.

### Survey sweep

All 36 cases in `apps.py` ran on both builds. Besides the Qt programs above, no program's exit code or first blocker changed. SumatraPDF creates 30 windows instead of 29, and VLC with `-I dummy` creates 1 instead of 0.

Two cautions for the next sweep:

- Copy the programs into the prefix instead of symlinking them. The runner rejects an image behind a symlinked directory ("unsafe file type or link"), so AutoHotkey, Rufus, Godot's console wrapper and sqlite3 had to be rerun from real copies. They then behaved the same on both builds.
- Audacity no longer exits 0. On both builds it times out in a modal loop after one scripted close, and exits 3 after 270 windows and 33 paints with two. The cause is not known, but it predates this branch.

### Wine `user32` tests

`scripts/win64/winetest.py build-gui/transmute-win64 user32`, 24 units, 90 s each:

| Build | clean | with failures | missing service | crash | timeout | checks | failed |
|---|---:|---:|---:|---:|---:|---:|---:|
| `c0f79b1b` | 1 | 6 | 10 | 6 | 1 | 1718 | 272 |
| this branch | 1 | 6 | 8 | 8 | 1 | 1998 | 304 |

There are no regressions against `baseline.json`, which this branch does not change. Failures rise because units run further:

- `msg` used to stop at `ImmDisableIME` with 0 checks. It now times out at 90 s with 272 checks and 32 failures. With `--timeout 300` it runs for 154 s and ends in the `TimerProc` crash below, with 340 checks and 40 failures. These are the harness's summary counts, which miss most of the unit because it crashes before its final summary: the raw log has 1960 "Test failed" lines. Compare raw logs when working on this unit.
- `clipboard` gets past `InSendMessageEx` and crashes later. `dde` runs 24 checks instead of 16. `input` no longer hangs and stops at `SetDoubleClickTime`. `sysparams` crashes instead of timing out.

### Left to do

- **Qt 6 programs.** They need `msvcp140_1` `std::pmr` support (qView, Flameshot) and a fix for CopyQ's `icuuc.dll` base collision (loader).
- **DB Browser warnings.** Its warnings box would disappear with a `NetworkListManager` class.
- **`win64_m6_com_shell_browse`.** It failed once under `ctest -j2` and passed 30 isolated runs. Watch it.

## Desktop programs (`feat/gui-apps`)

The goal of this branch: desktop programs that nobody here wrote start, show their main window, keep running and close normally.

Corpus cases (`tests/win64/corpus/apps.py`), before at `f1f6e728` and now in an empty prefix:

| Program | Before | Now |
|---|---|---|
| WinMerge | exit 125 after 28.9 s and 32,710 paints | exit 0, 0.4 s, 6 paints |
| Double Commander | exit 217, combo box fails with 1400 | exit 0, 2.5 s |
| MPC-HC | timeout | exit 0, 2.5 s |
| Audacity, first launch | timeout (300 s) | exit 0, 7 to 9 s; later launches 5 s |
| Ditto, Everything | timeout | exit 0, under 1 s, closed through the tray icon |
| Rufus | exit 125 | exit 0, 6.1 s |
| VLC, DirectDraw with window decorations | endless resizing | exit 0, 158 presents |
| qView | missing service | exit 0, 0.7 s |

PuTTY, Notepad4, Notepad++, SumatraPDF, KeePassXC, DB Browser for SQLite and VLC (dummy and Qt interface) still exit 0. Flameshot stops at `shell32` ordinal 6. CopyQ starts, but its case hands the window to a second process, which gets no event script.

Wine units (`winetest.py user32 comctl32 -j 1`), checks/failed, against `baseline.json`. The baseline was not regenerated:

| Unit | Baseline | Now |
|---|---|---|
| `user32:broadcast` | missing service | 32/0, clean |
| `user32:combo` | crash | 414/2 |
| `user32:dialog` | crash | 410/135 |
| `user32:listbox` | missing service | 1,391/398 |
| `user32:monitor` | missing service | 796/168 |
| `user32:scroll` | crash | 293/99 |
| `user32:static` | 362/45 | 437/9 |
| `user32:sysparams` | crash | 6,914/399 |
| `user32:clipboard` | 54,787/903 | 54,832/931, one more test function runs |
| `user32:dce` | 204/68 | 204/70 |
| `user32:win` | crash | timeout at 90 s; with more time it ends at the missing `SetShellWindow` |
| `user32:input` | missing service | timeout, a child calls address 0 |
| `user32:menu`, `dde` | missing service | crash later in the test |
| `comctl32:tab` | crash | 4,837/36 |
| `comctl32:toolbar` | crash | 1,739/32 |
| `comctl32:propsheet` | crash | 1,238/8 |
| `comctl32:trackbar` | crash | 1,641/5 |
| `comctl32:datetime` | 154/104 | 656/2 |
| `comctl32:monthcal` | 405/276 | 1,922/22 |
| `comctl32:listview` | 2,329/1,590 | 3,877/654 |
| `comctl32:pager` | 708/372 | 2,110/502 |
| `comctl32:header` | 353/274 | 629/108 |
| `comctl32:rebar` | 21/16 | 190/42 |
| `comctl32:combo` | 115/68 | 167/27 |
| `comctl32:updown` | 149/91 | 388/62 |
| `comctl32:subclass` | 296/100 | 302/67 |
| `comctl32:animate`, `status` | 16/6, 519/72 | 16/3, 519/67 |
| `riched32:editor` | 828/224 | 828/216 |

Still crashing: `user32:class`, `cursoricon`; `comctl32:treeview`, and `dpa`, `imagelist` and `misc`, which call exports that are missing. `user32:edit` and `winstation` stop at a missing service and `msg` still times out at 90 s. When `winetest.py` stops a unit at its time limit, the unit's child processes keep running; end them by hand.

### Handles and class procedures

- **USER and GDI handles** come from a table: 16 bits of slot, 16 bits of generation. Freed slots wait in a queue before they are used again, so a stale handle fails for a long time. When all slots are in use, creation fails with an error; the process is never ended. The maps that hold objects release the handle when an entry is erased. Do not derive an order from handle values: hooks and windows keep their creation order explicitly.
- **Built-in classes** (USER32, comctl32, RichEdit) each have a wide and an ANSI procedure that guest code can call. A window of a superclass gets its control state with its first message.
- **Procedure handles** (`0xffff1000` + n) stand for a window procedure of the other encoding. `CallWindowProc`, `SetWindowLongPtr` and `SetClassLongPtr` accept them.
- **The loader lock** no longer covers the lookup of services and images by address. It stayed held during `DllMain` and TLS callbacks, which deadlocked programs that wait there.

### Windows

- **Frames.** Borders, caption, menu bar and scroll bars lie between the window and its client rectangle. `gui/desktop.hpp` computes the widths once for `AdjustWindowRectEx(ForDpi)`, `WM_NCCALCSIZE` and `GetSystemMetrics`. The pointer sends `WM_NC*` messages there and caption buttons work. **The frame and its scroll bars are not drawn**; the mirror of `--show-window` shows the client area.
- **Sizes.** A window may have any size that fits 16 bits. Its drawing surface covers only what can be seen.
- **Activation.** Each input queue has its own active, focus and capture window. The foreground window belongs to one queue. When the active window goes away, its owner or the next window follows.
- **Parent and owner** are separate fields. Use `Window::above()` for "whichever there is". A window whose parent's thread has ended stays an orphan until its own thread looks for messages.
- **Z-order.** New children go to the back. Topmost windows stay above the others and take the windows they own along.
- **DPI awareness contexts** have the Windows values and are kept per thread.
- **TimerProc exceptions** are swallowed by `DispatchMessage`, unless `SetUserObjectInformation(UOI_TIMERPROC_EXCEPTION_SUPPRESSION)` says otherwise.

### Dialogs

- **A modal loop waits like `GetMessage`.** It ends with error 1459 only if nothing can ever arrive: no visible window, script, timer, incoming message or other thread. While it runs it does not count as "constructing", so scripts and the user reach the dialog.
- `EndDialog` enables the owner. An idle dialog sends `WM_ENTERIDLE`. `WM_CLOSE` posts `IDCANCEL` instead of destroying the dialog.
- **Message boxes, task dialogs and name prompts** (`make_task`) are ordinary dialogs. A script answers them as before, for example `class=#32770 command 7`. Without a script, a user with `--show-window` can answer. `win64_presentation_tests` does so with the mouse, Enter, Escape and the close button. Without a script and a visible window they still fail with 1459. The file and folder dialogs ask for a name only.
- **Property sheets** are in `gui/property_sheet.hpp` (`win64_gui_sheet`).

### Writing a control

A control class derives from `controls::Control` and sees its window only through `controls::Host` (`gui/control.hpp`). To add one, add its atom, a case in `make_control` (`controls.cpp`) and the atom in the creation switch in `gui.cpp`. Without the last step the class exists but its windows do nothing.

- **On this interface:** ComboBox, tab control, toolbar, track bar, month calendar, date picker, hot key, IP address, pager, animation, SysLink. Static and Button draw through `button_face.hpp`.
- **Older ones** with their own state in `Window`: Edit, list box, list view, tree view, rebar, status bar, tooltips, progress, up-down.
- A call that reaches guest code can destroy the window. Check `gone()` after it.
- `CreateToolbarEx` takes the size of the pictures, not of the buttons. Wine's tests, which pass on Windows, show it.
- A control must invalidate itself only when it changes. A tab control that repainted after each query made WinMerge paint 32,710 times.

New user32 services without per-window state belong in `gui/user_services.hpp`.

### Loopback and event scripts

- **Private TCP is shared by a process tree.** A listener is a Unix-domain socket in a directory that only this user can open. Audacity's plug-in host talks to the program this way. UDP and named pipes are still private to one process.
- **Scripts** can use `tray click`, `tray menu` and `title="TEXT"`. Ditto and Everything are tray programs: closing their window hides it, on Windows too. Their corpus cases now choose Exit from the icon's menu.
- `--prefix-init` creates the standard folders in a prefix. `TRANSMUTE_LOG_DIALOGS=1` reports windows, message boxes and popup menus on stderr. `apps.py` lists message boxes under `messages`: a program can show an error and still end with 0. `TRANSMUTE_CAPTURE_DIR=DIR` keeps the last picture of each visible window as `window-<hwnd>.ppm`. `TRANSMUTE_LOG_DEBUG=1` prints what the program and its children pass to `OutputDebugString`, which is where many programs explain a failed start. `TRANSMUTE_LOG_EXCEPTIONS=1` reports every guest exception with its image offset and the callers found on the stack. It showed that the rare exit 217 of Double Commander is most likely a race in the program: a queued background result, which looks like the free disk space of a panel, reaches `doublecmd.exe+0x91970` after a scripted close has already destroyed the panels. It happened once in 150 runs, on the first and slowest start.

### Left to do

- **What a user sees with `--show-window`.** Frames and scroll bars are not drawn. Lists scroll by wheel and keyboard. Tooltips have no hover timer, and the file dialog has no file list.
- **Tree view.** Labels cannot be edited and tooltips are missing. Wine's unit also reads undocumented fields behind an `HTREEITEM` and stops there.
- **List view** shows every view as rows.
- **Toolbar.** `TB_SAVERESTORE` and `TB_CUSTOMIZE` are missing, and the line above it is not drawn.
- **Edit** ignores its font and most `EM_*` messages.
- **Messages.** `WM_SETCURSOR` and `WM_MOUSEACTIVATE` are not sent when a mouse message is retrieved. `WM_PARENTNOTIFY` and most `EVENT_OBJECT_*` events are not sent.
- **user32 names:** `GetIconInfoExA/W`, `SetWindowCompositionAttribute`, `RegisterSuspendResumeNotification`, `SetShellWindow`, `DdeConnectList`, `DdeQueryNextServer`. **comctl32:** `DllGetVersion`, `RegisterClassNameW`, `ImageList_Read/Write/Merge` and several ordinals.
- **Version 6 controls.** Activation contexts carry no manifest, so Wine's version 6 comctl32 units (button, combo, listbox, edit) cannot start.
- **Other areas.** `LockFileEx` with a length of all ones fails with 87 (Audacity's Crashpad). `FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM)` lacks texts such as 1400. `GetProcAddress` misses `NtMapViewOfSection` and `K32GetMappedFileNameW` (MPC-HC). `gdi32` lacks `GdiGetCharDimensions` and `MirrorRgn`.

## Kernel, crypt32, SSPI and Winsock (`feat/kernel-jobs`)

This branch covers process control, the security libraries and Winsock. Its owned fixtures are `win64_compat_process` (jobs, completion messages and debug events) and `win64_compat_crypto` (certificates, DPAPI, an NTLM handshake with signing and sealing, and `WSAAsyncSelect`/`WSARecvMsg`). Both run on both engines.

| Area | Change |
|---|---|
| Jobs (`jobs.cpp`) | Limits, accounting, the process ID list, UI restrictions, end-of-job time, CPU rate and completion filters, each stored and queried with its documented length. A completion port association posts `JOB_OBJECT_MSG_NEW_PROCESS`, `EXIT_PROCESS`, `ABNORMAL_EXIT_PROCESS` and `ACTIVE_PROCESS_ZERO`. `KILL_ON_JOB_CLOSE`, breakaway and `PROC_THREAD_ATTRIBUTE_JOB_LIST` are honoured. Jobs are process-local: children report to them through `Child::on_exit`, but named jobs are not shared between runtimes |
| Debugging | `CreateProcess(DEBUG_PROCESS)`, `DebugActiveProcess(Stop)`, `WaitForDebugEvent`, `ContinueDebugEvent`, `DebugBreakProcess` and `DebugSetProcessKillOnExit` for child runners. The debugger sees `CREATE_PROCESS`, a breakpoint and `EXIT_PROCESS`. A debuggee is held at its start gate until the breakpoint is continued. There are no thread, DLL or exception events from inside a child, and `ReadProcessMemory` on a child is not supported |
| Loader, threads | `DONT_RESOLVE_DLL_REFERENCES`, PE images with unaligned `SizeOfImage` or headers, and `PEB->Ldr` with all three module lists. `Ldr*` services, `NtQueryInformationThread`/`NtSetInformationThread`. `kernel32:thread` runs to completion |
| Function tables | `RtlAddFunctionTable` only records a table, as Windows does: unaligned, empty, unsorted, overlapping and repeated registrations succeed, and lookups take the first registered table that covers the PC |
| Elevation | A main image whose manifest asks for `requireAdministrator` or `highestAvailable` runs as if consent was given. The token reports `TokenElevationTypeFull` and lists `BUILTIN\Administrators`; otherwise it is the limited default. Nothing on the host changes. `RegLoadKey` still fails with 1314 |
| kernel32, setupapi, shell | Volume enumeration (A), `DefineDosDevice`, mount points, `GetOverlappedResultEx`, `EnumUILanguages`, `SetThreadUILanguage`, `NtRemoveIoCompletion`/`NtSetIoCompletion`. setupapi device classes enumerate empty, and the `CM_*` tree has only its root. `SHChangeNotifyRegister` and `SHCreateDirectoryEx`. Resource data may lie outside the resource directory (UPX) |
| CSP (`random.cpp`, `digest.cpp`) | `CryptContextAddRef`, `CryptGetProvParam`, `CryptGetUserKey`, RSA public `CryptImportKey`, `CryptVerifySignature` (Security.framework). Private-key generation, export and signing fail with documented NTE codes |

### crypt32

`der.cpp` reads and writes X.690 DER. `crypt32_codec.cpp` maps the RFC 5280, RFC 5652 and RFC 6960 structures to the guest's `CRYPT_*`/`CERT_*` layouts, and `cert_store.cpp` (`CertStores`) is the object layer. `crypt::Layout` builds a guest structure and the out-of-line data its pointers refer to in one allocation, which is how `CryptDecodeObjectEx` returns its results.

- **Encode/decode types:** names and RDN values (`CertStrToName` and `CertNameToStr` both ways), certificates, bare TBSCertificates, CRLs and TBSCertLists, extensions, key usage, basic constraints, alternative names, public keys, RSA keys, integers and bit strings, octets, times, sequences of any, content info, PKCS#7 signed data, signer info (decode), and the OCSP request and response structures.
- **Stores:** memory, collection, system (empty), message, PKCS#7, serialized and file stores. They hold certificate, CRL and CTL contexts with all add dispositions, properties and the common find types. `CertSaveStore` writes the serialized ("CERT") or PKCS#7 form.
- **Chains and messages:** chains end at an untrusted root and policy checks report that. `CryptMsg*` decodes data and signed messages and verifies signers, including the messageDigest attribute and the RSA signature. `CryptQueryObject` reads Authenticode signatures embedded in PE files (`WIN_CERTIFICATE`).
- **DPAPI:** `CryptProtectData` produces `"TMDP"`, a 16-byte salt, a 16-byte IV, the UTF-16 description, AES-256-CBC ciphertext and an HMAC-SHA256 tag. Keys are HMAC-SHA256 of a 32-byte random secret over a purpose label, the salt and the optional entropy. The secret lives in the prefix at `C:\ProgramData\Microsoft\Protect\transmute.key` and is created on first use. Blobs therefore open in any run of the same prefix and nowhere else. `CRYPTPROTECT_LOCAL_MACHINE` uses the same key, because there is one account.

### secur32 and the local account

`sspi.cpp` (`SecurityPackages`) provides Negotiate and NTLM (MS-NLMP) for secur32 and sspicli. The only account is `TRANSMUTE\Transmute` with an empty password. It is the default for credentials without an identity, and the only one `AcceptSecurityContext` admits. A client may present other credentials, and they work against a real server, but the in-process server denies them with `SEC_E_LOGON_DENIED`. NTLMv2 responses, extended session security and key exchange are always negotiated. Signing and sealing keys, RC4 states and sequence numbers are kept per direction. `READONLY_WITH_CHECKSUM` buffers are signed but not sealed. Without SIGN or SEAL the signature is the dummy (version 1, zeros).

`LsaGetLogonSessionData` reports the account's interactive session, whose LUID `TokenStatistics` returns. `LsaCallAuthenticationPackage` answers Negotiate's caller-name query with `STATUS_NO_SUCH_LOGON_SESSION` and Kerberos ticket-cache queries with an empty cache.

### Results

| Program | Before (`c0f79b1b`) | Now |
|---|---|---|
| Godot console wrapper (`--headless --version`) | exit 255 (job completion port) | exit 0 |
| DDNet (private network) | "could not open the network client" | IPv4 client open, Vulkan context, main loop |
| rufus | UPX stub's missing imports (exit 0x50000) | imports bind, elevation and signature checks pass, 11 windows; its main dialog fails with 1407 because `LoadLibrary("Riched20")` fails |

Wine units for the DLLs this branch owns. The state columns give clean/failed/missing service/crash/timeout. The "before" numbers come from `c0f79b1b`:

| DLL | units | before | after | checks / failures before | checks / failures after |
|---|---:|---|---|---:|---:|
| kernel32 | 33 | 3/11/11/7/0 | 3/15/7/6/1 | 1,651,920 / 346,843 | 1,655,991 / 347,825 |
| ntdll | 26 | 5/4/4/11/0 | 5/4/4/11/0 | 2,309,357 / 139,810 | 2,309,357 / 139,804 |
| advapi32 | 12 | 0/0/7/0/0 | 0/1/6/0/0 | 0 / 0 | 58 / 40 |
| crypt32 | 15 | 0/1/14/0/0 | 2/11/0/2/0 | 16 / 11 | 11,931 / 2,688 |
| secur32 | 5 | 0/1/4/0/0 | 3/2/0/0/0 | 3 / 1 | 460 / 59 |
| ws2_32 | 3 | 0/0/1/2/0 | 0/1/0/1/1 | 0 / 0 | 1,324 / 871 |

- **secur32:** `negotiate`, `main` and `ntlm` are clean. `secur32` fails only its Kerberos check, and `schannel` fails without a TLS package.
- **crypt32:** `main` and `protectdata` are clean and eleven more run with failures. `chain` crashes because it needs an AIA issuer fetch, and `store` because it needs PFX import. Before, both stopped at missing services.
- **ws2_32:** `sock` reaches `test_accept` and times out there (alertable waits). `afd` runs 1,324 checks, and `protocol` stops where it needs DNS.
- **kernel32:** `thread`, `toolhelp`, `process` and `volume` now run. `debugger` runs 36 checks and then times out. `module` gets past its missing services and then crashes in the test.
- **advapi32:** `crypt` runs.

### Remaining

- rufus needs RichEdit (`riched20.dll`), which belongs to the RichEdit/GDI branch. It should then list no removable drives, since setupapi and the volume APIs report none.
- crypt32: `PFXImportCertStore` (PKCS#12) crashes `crypt32:store`. `crypt32:chain` needs AIA issuer fetching. Encoding of CTLs, policy mappings, name constraints, CRL distribution points, authority information access, and CMS signer info is still missing, so `crypt32:encode` has ~950 failures.
- secur32: no Schannel or Kerberos package.
- Winsock: blocking calls are not alertable; the private network has no overlapped I/O, `IP_PKTINFO` or AFD (`ws2_32:afd` runs 1,324 checks); `ws2_32:protocol` needs real DNS.

## Vulkan and Direct3D (`feat/d3d`)

The built-in Direct3D 11/DXGI on Metal (`graphics.cpp`, `metal.mm`, `dxbc.cpp`) remains the default and is the only route that passes the D3D11 fixtures. Vulkan is a built-in `vulkan-1.dll` over MoltenVK. DXVK and vkd3d-proton are strictly opt-in: unmodified third-party DLLs, downloaded by pinned scripts into ignored directories and never committed.

### vulkan-1.dll over MoltenVK

`scripts/win64/fetch-moltenvk.sh` fetches the following into `artifacts/tools/moltenvk`. The runner dlopens the dylib from there, or from `TRANSMUTE_MOLTENVK`.

| Download | SHA-256 |
|---|---|
| MoltenVK 1.4.2 release (Apache-2.0) | `f95765a6229cb7b915990a2890ce12ebe36a730b021545d3d52ae69ce4c4024e` |
| `libMoltenVK.dylib` | `aef00b13bcc808adf15b85bef9ae67393d92be7ed5dfe41cad16fa809e4a4c5f` |
| `vk.xml` 1.4.357 | `264d0d7350e37d70c82407fb430d085040fc01a9a961d43dec8c2d6ed1dfd183` |

`tools/vulkan/gen_vulkan.py` generates `src/win64/graphics/vulkan_table.inc` (674 structs, 423 commands) from that registry. How the DLL bridges guest and host:

- **Struct layouts.** Every struct's LLP64 (Win64) layout is computed and compared with the arm64 layout; they agree. Input and output `pNext` chains are translated link by link. The fixture's own declarations were also checked against MoltenVK's `vulkan_core.h`/`vulkan_win32.h` for `x86_64-windows`.
- **Proc addresses.** `vkGetInstanceProcAddr`/`vkGetDeviceProcAddr` return guest-callable stubs.
- **Callbacks.** `VkAllocationCallbacks` and debug-utils/debug-report messengers call back into guest code, on both engines.
- **Mapped memory.** `vkMapMemory` aliases the host mapping into guest address space, so the pointer is guest-addressable in both memory modes (flat and `TRANSMUTE_FLAT_MEMORY=0`).
- **Surfaces.** `VK_KHR_win32_surface` creates a `VK_EXT_metal_surface` on a hidden standalone `CAMetalLayer`.
- **Present.** At `vkQueuePresentKHR` the runtime submits a copy of each swapchain image into a host buffer. The copy waits on the guest's semaphores and signals the semaphore the real present then waits on. The pixels go to the off-screen window bitmap.
- **Worker-thread presents.** These are queued and delivered on the main thread at its next service call.
- **Log level.** `MVK_CONFIG_LOG_LEVEL` defaults to 0, so MoltenVK writes nothing to stderr.

```sh
scripts/win64/fetch-moltenvk.sh
build-d3d/transmute-win64 --engine jit --stats build-d3d/fixtures/vulkan.exe
# Vulkan triangle verified 528 covered pixels across 3072 pixels
#   "vulkan":{"calls":161,"instances":1,"devices":1,"mapped_bytes":32768,"callbacks":6,...}, fallback 0
build-d3d/transmute-win64 --engine jit --stats build-d3d/fixtures/vulkan_swapchain.exe
# Vulkan swapchain presented 4 frames to a hidden window
#   "vulkan":{"calls":147,...,"presents":4,"window_frames":4,...}, fallback 0
ctest --test-dir build-d3d -R 'win64_(m6_vulkan|m6_vulkan_swapchain|d3d_route|d3d_probe)$' --output-on-failure
```

`vulkan.exe` is freestanding and carries its own minimal Vulkan declarations (`tests/win64/graphics/vulkan.h`) and SPIR-V (`spirv.py`). It renders a 64×48 triangle offscreen and checks every pixel. It also exercises:

- a guest allocator;
- a debug messenger, both on the instance and chained at creation;
- driver properties and Vulkan 1.3 features;
- mapped buffers and a host barrier.

`vulkan_swapchain.exe` presents:

- red and green frames from the main thread;
- a blue frame from a worker thread;
- a white frame after a resize, recreated through `oldSwapchain`.

It reads every frame back with `GetPixel`. Both fixtures run on both engines.

**What MoltenVK 1.4.2 exposes on this M1:**

- Versions: instance and device API 1.4.357, conformance 1.4.4.0.
- Extensions: 18 instance and 130 device extensions.
- Memory: one 16 GiB heap.
- Queues: four families, each graphics, compute and transfer.
- Limits: 8 bound descriptor sets, 16 samplers and 31 uniform/storage buffers per stage, 4096-byte push constants.

Core features it lacks:

| Version | Missing features |
|---|---|
| 1.0 | `geometryShader`, `logicOp`, `depthBounds`, `wideLines`, `pipelineStatisticsQuery`, `shaderStorageImageMultisample`, `shaderCullDistance`, `shaderFloat64`, `shaderResourceResidency`, all `sparse*`, `variableMultisampleRate` |
| 1.1 | `multiviewGeometryShader`, `multiviewTessellationShader`, `protectedMemory` |
| 1.2 | `drawIndirectCount`, `samplerFilterMinmax`, `shaderBufferInt64Atomics`, `shaderSharedInt64Atomics`, `bufferDeviceAddressCaptureReplay`/`MultiDevice`, `vulkanMemoryModelAvailabilityVisibilityChains` |
| 1.3 | none |

Extensions and extension features it lacks:

- No extension: `VK_EXT_transform_feedback`, `VK_EXT_depth_clip_enable`, `VK_EXT_custom_border_color`, `VK_EXT_conservative_rasterization`, `VK_EXT_mutable_descriptor_type`.
- Extension present but feature off: `VK_EXT_robustness2` reports `robustBufferAccess2=0` and `nullDescriptor=0`. A native probe without Transmute returns the same values.

### Opt-in DXVK and vkd3d-proton

```sh
scripts/win64/fetch-dxvk.sh [3.2.1|2.7.1|2.3.1|2.0|1.10.3]   # artifacts/win64/dxvk/<version>, `current` -> 3.2.1
scripts/win64/fetch-vkd3d-proton.sh                          # artifacts/win64/vkd3d-proton/3.2 (needs zstd)
transmute-win64 --d3d dxvk[=DIR] ...        # d3d9, d3d10core, d3d11, dxgi (+ d3d8, d3d10, d3d10_1 if present) from DIR
transmute-win64 --d3d vkd3d[=DIR] ...       # d3d12, d3d12core from DIR plus DXVK's dxgi.dll
transmute-win64 --d3d dxvk=DIR --d3d vkd3d  # vkd3d-proton with a specific DXVK's dxgi.dll
transmute-win64 --d3d builtin ...           # reset; also the default
```

How the routes behave:

- `TRANSMUTE_DXVK` and `TRANSMUTE_VKD3D_PROTON` (environment, or CMake cache) replace the default directories.
- A named DLL that is missing stops the launch with a message naming the fetch script.
- DXVK 2.0 and later ship `d3d10core.dll` but neither `d3d10.dll` nor `d3d10_1.dll`. With those, a program that imports one of the two gets the built-in one on Metal (see "Direct3D 10 on Metal").
- Replaced modules keep the guest path `C:\Windows\System32\<name>`.
- Child processes inherit the routes.
- `win64_d3d_route` checks all of this with an owned stand-in DLL on both engines.

Pinned archives:

| Archive | SHA-256 |
|---|---|
| DXVK 3.2.1 | `18798917339c189a6b310f7f72a52fb85bbffc3b2c947b7934b5d271e522405c` |
| DXVK 2.7.1 | `d85ce7c79f57ecd765aaa1b9e7007cb875e6fde9f6d331df799bce73d513ce87` |
| DXVK 2.3.1 | `c51416d873ced17a6a52d1fb288f887148e9ab7841f25233b6aae24853956d2c` |
| DXVK 2.0 | `3852f8b4a0c23fd723c9ce06ba8c36d8f84d891755a5d00bec1cd7f609a62477` |
| DXVK 1.10.3 | `8d1a3c912761b450c879f98478ae64f6f6639e40ce6848170a0f6b8596fd53c6` |
| vkd3d-proton 3.2 | `48c7bec7ce0846d045d97998a66a9d1a34bc7643ef6dae75a3cb81e810d08d9b` |

The DXVK 3.2.1, DXVK 2.7.1 and vkd3d-proton 3.2 pins equal GitHub's asset digests.

DXVK's MinGW DLLs needed new runtime pieces, each with a fixture:

- the `RtlUnwindEx` target context that libgcc's personality edits (`m3_target_context`);
- the restartable `mbrtowc`/`wcrtomb` family, collation, `wctob`/`btowc` (`crt_locale`);
- `D3DKMT*`, `QueryDisplayConfig` and empty SetupAPI device sets (`compat_display`);
- numbered CRT locks during process exit.

**`TRANSMUTE_VULKAN_PRETEND`** is diagnostics only, for measurement, never for use:

- `TRANSMUTE_VULKAN_PRETEND=geometryShader,shaderCullDistance` reports the named `VkPhysicalDeviceFeatures` members as supported.
- It strips them again from `vkCreateDevice`.
- This reveals the next requirement of a client. A pretended feature still does not work.

**Results on MoltenVK 1.4.2:**

| Route | Result | First blocker (log) |
|---|---|---|
| DXVK 3.2.1, 2.7.1 (D3D9/11, DXGI) | no adapter | `Skipping: Device does not support required feature 'geometryShader'` |
| … pretending `geometryShader` | no adapter | 3.2.1: `shaderCullDistance`, then `depthClipEnable (extension: VK_EXT_depth_clip_enable)`. 2.7.1: `robustBufferAccess2 (VK_EXT_robustness2)` |
| DXVK 2.3.1, 2.0 | adapter, no device | `Maximum supported feature level: 0`, `DxvkAdapter: Failed to create device` (pretending does not help) |
| DXVK 1.10.3 | adapter, no device | `vkCreateDevice` rejects the requested `geometryShader`/`shaderCullDistance` |
| DXVK 1.10.3 pretending both | **D3D9 works; D3D11 only at feature level 9_3** | D3D9 clears and presents green to the hidden window. D3D11 refuses 10_0 and above. MoltenVK lacks `VK_EXT_transform_feedback` and `VK_EXT_depth_clip_enable`, which DXVK's feature-level check is understood to need; inferred, not traced |
| vkd3d-proton 3.2 with DXVK 3.2.1 dxgi | `D3D12CreateDevice` = `E_FAIL` | `d3d12_get_adapter: Failed to create DXGI factory` (DXVK's adapter filter) |
| vkd3d-proton 3.2 with DXVK 1.10.3/2.3.1 dxgi | `E_INVALIDARG` | `vkd3d_init_device_caps: Lacking support for transform feedback`. It also warns that `VK_EXT_dynamic_rendering_unused_attachments` is required |

No unmodified DXVK release starts a device on MoltenVK 1.4.2. The newest that works at all is 1.10.3, and only with the two core features stripped. DXVK 3.x itself says that it needs "a Vulkan 1.3 capable setup". The features it lacks on MoltenVK:

- `geometryShader` and `shaderCullDistance` (core);
- `VK_EXT_depth_clip_enable`;
- `robustBufferAccess2`/`nullDescriptor`;
- for D3D11 10_0+ in 1.10.3, apparently `VK_EXT_transform_feedback`.

vkd3d-proton needs `VK_EXT_transform_feedback` before anything else, then DXVK's dxgi for adapters. Neither can be emulated by pretending.

`win64_d3d_probe` runs `tests/win64/graphics/d3d_probe.c` on both engines. It records:

- the built-in route (D3D11 at feature level 11_0, D3D9 clearing and presenting green, no D3D12);
- the DXVK 1.10.3 results above;
- the vkd3d-proton blocker.

The last two run only when DXVK 1.10.3, vkd3d-proton and MoltenVK are fetched. The test fails if a recorded blocker goes away, so that this section gets updated.

**Built-in versus `--d3d dxvk` on the 34 D3D11/DXGI fixtures** (JIT, exit status, `2cd924fe`):

| Route | Result |
|---|---|
| Built-in | all 34 pass |
| DXVK 3.2.1 | all fail for want of an adapter: exit 1 (2 for `composite`, 11 for `d3d11`/`triangle`), or an unhandled C++ exception for `swapchain` |
| DXVK 1.10.3 pretending | only `sample_defaults` passes |

Notes on the DXVK 1.10.3 run:

- `sample_defaults` passes at feature level 9_3, with real DXBC shaders, through DXVK, SPIR-V and MoltenVK: 615 Vulkan calls.
- The others fail their own checks at 9_3.
- `slots` ends in an unhandled DXVK exception.

Alternating paired runs of `sample_defaults`, 9 pairs, fallback and interpreted counts 0:

| Route | Median | Range |
|---|---|---|
| Built-in | 73 ms | 62–95 ms |
| DXVK 1.10.3 | 288 ms | 244–332 ms |

Direct3D 9 now also has a built-in route; see [Direct3D 9 on Metal](#direct3d-9-on-metal-featd3d9).

**Real programs** are blocked before graphics on this branch:

| Program | Stops at |
|---|---|
| Godot 4.3 `--rendering-driver vulkan` | GNU ld empty `.pdata` entries (fixed on `feat/graphics`, `dec3099f`) |
| Chocolate Doom 3.1.1 (SDL2 tries D3D9 first) | the same, plus `libgomp-1.dll`'s zero-length entry, then `ucrtbase!__p__acmdln` |
| GZDoom 4.14.2 Vulkan | `DINPUT8.dll!DirectInput8Create` |
| DDNet 19.1 | `ktmw32.dll!CreateTransaction` |

None reached a Vulkan call, so a real-program DXVK, vkd3d-proton or Vulkan comparison remains open after merging the compatibility branches.

## Direct3D 9 on Metal (`feat/d3d9`)

`d3d9.dll` is built in (`src/win64/graphics/d3d9.cpp`, `d3d9_shader.cpp`), written from the public D3D9 documentation and behavioural tests. It shares the Metal queue, presentation and statistics with the D3D11/DXGI path; `Graphics` creates it on first use and routes `D3D9.*` services and the `d3d9.dll` exports to it. `--d3d dxvk` still replaces it with DXVK's `d3d9.dll`.

What works:

- `Direct3DCreate9`/`Direct3DCreate9Ex`, one adapter with display modes, formats, caps, `CheckDeviceFormat`/`CheckDepthStencilMatch`, `Direct3DShaderValidatorCreate9` and the `D3DPERF_*` stubs.
- Devices and `Ex` devices with windowed hidden-window presentation, additional swap chains, `Reset`/`ResetEx`, `Present`/`PresentEx`, `GetFrontBufferData`, gamma ramps, cursor and dialog-box stubs. Implicit swap chains, back buffers and auto depth surfaces follow the documented reference-count rules.
- Vertex and index buffers (including `Lock` flags and `DrawPrimitiveUP`/`DrawIndexedPrimitiveUP`), FVF and vertex declarations, stream frequency instancing, all primitive types (fans are converted to indexed lists).
- The fixed-function pipeline generated as MSL: transforms and RHW vertices, lighting with materials and up to eight lights, vertex fog, texture coordinate generation and transforms, eight texture stages with all `D3DTOP` operations, alpha test, user clip planes.
- Shader model 1.1–3.0 vertex and pixel bytecode translated to MSL (`TRANSMUTE_D3D9_MSL=1` dumps it under `--trace`), including flow control, relative addressing, `def`/`defi`/`defb`, texture ops of ps 1.x.
- 2D, cube and volume textures, surfaces, render targets, depth-stencil (D16/D24S8/D24X8/D32 and lockable D16/D32F), DXT1–5, YUY2/UYVY/NV12/YV12 surfaces (plain ones; `StretchRect` converts them to RGB), mip levels, `Lock`/`Unlock` with dirty regions, `UpdateSurface`, `UpdateTexture`, `StretchRect`, `ColorFill`, `GetRenderTargetData`, `GenerateMipSubLevels`, sampler and render states, scissor, blending, stencil, depth bias, colour write masks, sRGB, occlusion/event queries, state blocks (capture, apply, recording), private data.

Fixtures, all passing on both engines:

| Test | Checks |
|---|---|
| `win64_m6_d3d9` | 64x48: FFP RHW quad, managed texture fan, SM2 VS/PS with depth rejection and base vertex, texture modulate; `GetRenderTargetData` of all 3,072 pixels; 5 draws, 1 present, 0 live objects |
| `win64_m6_d3d9_pipeline` | 128x128, 16 tiles: lighting, stencil, blending, alpha test, state blocks, cube and volume textures, SM3 loops and branches, ps 1.1, scissor, `MAXMIPLEVEL`, instancing, occlusion query (1,024 samples), render to texture, `ColorFill`+`StretchRect`, `UpdateTexture` |
| `win64_m6_sdl_d3d9` | unmodified SDL 2.30.10 (`scripts/win64/fetch-sdl2.sh`, SHA-256 `eacb331e9ef8615f4d7039a55a83d192fb4983086b317592115bac16489b13f0`) with `SDL_RENDER_DRIVER=direct3d`: clear, fill, alpha-blended fill, scaled texture copy, `SDL_RenderReadPixels`; skipped (77) when SDL2 is not fetched |
| `win64_d3d_probe` | the built-in D3D9 route clears and presents green |

Wine `d3d9_test` (`scripts/win64/winetest.py build-d3d/transmute-win64 d3d9 -j1`, JIT, `79748d9a`): all four units run to completion, 385,909 checks, 2,236 failed, no crashes or timeouts.

| Unit | Checks | Failed |
|---|---:|---:|
| d3d9ex | 2,640 | 236 |
| stateblock | 14,738 | 16 |
| device | 160,330 | 644 |
| visual | 208,201 | 1,340 |

Missing or known wrong:

- `d3dx9_*.dll`. (`ddraw.dll` and `d3d8.dll` are described below.)
- YUY2/UYVY textures (scratch pool only) and compressed volume textures sample as black; point sprites and point size, table fog and some fog/vertex-shader combinations, N-patches, software vertex processing differences, multisampled render targets render single-sampled.
- Some `d3d9ex` resource creation pool/usage combinations return the wrong result.
- Only windowed presentation to a hidden window has been tested; full-screen devices and display mode changes are not.

## Direct3D 10 on Metal

`d3d10.dll` and `d3d10_1.dll` are built in (`src/win64/graphics/d3d10.cpp`) as a layer over the D3D11/DXGI path. A D3D10 object is the D3D11 core's own object behind a D3D10 vtable. The layer only translates what differs: the merged device and context, 3-argument shader creation, `Map` on the resource, integer viewports, and the buffer, blend and depth view descriptions. `--d3d dxvk` still replaces either DLL when DXVK's directory has it.

- Exports: `D3D10CreateDevice`, `D3D10CreateDeviceAndSwapChain` and their `...1` variants. The blob, effect and shader reflection exports are missing.
- A D3D10 pipeline holds no reference to what is bound to it, and the last `Release` unbinds the object. The core counts one per slot for both versions, so `bound()` in `graphics.cpp` hides that part from a D3D10 program.
- GS buffers, views and samplers can be set and read back, but geometry shaders cannot be created. Also missing: stream output, `DrawAuto`, `ResolveSubresource`, 1D and 3D textures, counters, private data, exception mode, shared resources and `ID3D10Multithread`. A call to a missing method is reported as `ID3D10<Interface>.slot<N>`.
- `win64_d3d10_tests` checks every vtable slot by name, the structures, reference counts, and an ImGui frame between a state backup and restore. The `dx10` ImGui example in `scripts/imgui` covers a real program.

## OLE Automation, structured storage and the shell namespace (`feat/com-typelib`)

Everything here comes from public specifications (Microsoft Learn, [MS-OAUT], [MS-CFB], [MS-OLEPS]) and observed test behaviour. The type libraries used by our tests are written by the runtime's own `CreateTypeLib2`.

| Area | Files in `src/win64/runtime` | What works |
|---|---|---|
| Type libraries | `com_typelib.cpp`, `typelib_format.cpp`, `typelib.hpp` | Loading, registering and looking up MSFT libraries; `ITypeLib2`, `ITypeInfo2`, `ITypeComp`; `CreateTypeLib2` and the `ICreateType*` writers; `ITypeInfo::Invoke`, `DispCallFunc`, `CreateStdDispatch`, `CreateDispTypeInfo` |
| VARIANT, SAFEARRAY | `com_variant.cpp`, `com_array.cpp`, `automation_ordinals.hpp` | Arithmetic, formatting, array descriptors and the oleaut32 ordinals |
| Structured storage | `com_storage.cpp` | Compound files on a path, an `HGLOBAL` or a guest `ILockBytes`; version 3 is written, 3 and 4 are read; direct, transacted, simple and SWMR modes; property sets |
| PROPVARIANT | `com_propvariant.cpp` | `PropVariantClear`, `PropVariantCopy`, `FreePropVariantArray` |
| Shell namespace | `com_shell.cpp`, `shell.cpp`, `shell/pidl.hpp` | Desktop, Computer and file system folders; the `IL*` exports; `SHBindToParent`; known and special folder ID lists; `DllGetVersion`; `DoEnvironmentSubst` |

Absolute item lists now start with a 20-byte Computer item, then the drive, then one item per path component. `depth()` in `com_shell.cpp` must count that first item. A new prefix also receives every CSIDL folder, including `Program Files (x86)`.

The CTest entries are `win64_m6_com_typelib`, `win64_m6_com_storage` and `win64_m6_com_shell_folder`. `olefile` with strict checks also accepted the compound file that the storage fixture writes.

Applications, before this branch and now:

| Program | Before | Now |
|---|---|---|
| WinMerge | `oleaut32!LoadTypeLib` | Loads its type library, then stopped in USER32. Fixed in [`feat/gui-apps`](#desktop-programs-featgui-apps), like the two below |
| Ditto | `oleaut32` ordinal 184 | No missing service or exception; idle in `GetMessageW` until the 40 s limit |
| Double Commander | `shell32!SHGetFolderLocation` | 23 windows, 3 paints, then exits 217 after `CreateWindowExW` fails with error 1400 for a combo box |

Wine units that changed (all of them stopped at a missing service before):

| Unit | Now |
|---|---|
| `shell32:shellpath` | clean, 403 checks |
| `ole32:propvariant` | 1,577 checks, 1 failed |
| `ole32:stg_prop` | 248 checks, 2 failed |
| `ole32:storage32` | 18,954 checks, 1,474 failed; about 1,465 probe the byte-range locks Windows takes on a docfile |
| `oleaut32:safearray` | 11,559 checks, 23 failed |
| `oleaut32:typelib`, `tmarshal`, `dispatch`, `vartype`; `shell32:shlfolder` | run further, then crash |
| `oleaut32:vartest`, `varformat`; `ole32:ole2`, `defaulthandler` | stop at a later missing service |

Missing:

- SLTG (old format) type libraries are rejected, and there is no type-library marshalling (`tmarshal`).
- `stdole` lacks `IFont`, which stops `oleaut32:typelib`.
- File, item and composite monikers, `OleCreate`, `OleCreateDefaultHandler`, and the `*_UserSize` marshalling helpers.
- `CLSID_ShellLink`, so `.lnk` files cannot be created or read. Control Panel and the other virtual folders have ID lists but cannot be bound.
- `VarTokenizeFormatString`. `vartest` and `vartype` need `SetLocaleInfoW` and a non-ASCII `lstrcmpA` from kernel32.
- Docfile byte-range locks: the full sharing rules are enforced inside one process only.

## DirectDraw, Direct3D 7 and Direct3D 8 (`feat/ddraw-d3d8`)

`ddraw.dll`, `ddrawex.dll` and `d3d8.dll` are built in, written from the public documentation and behavioural tests. Both Direct3D versions are vtables over the Direct3D 9 device core (`d3d9::Runtime::invoke`), so they share its fixed-function pipeline, shader translator, resources and presentation.

| File in `src/win64/graphics` | Contents |
|---|---|
| `ddraw.cpp`, `ddraw_impl.hpp` | `IDirectDraw` 1, 2, 4 and 7, surfaces 1–4 and 7, palettes, clippers, gamma control, cooperative levels, display modes, flips and presentation |
| `ddraw_pixels.cpp` | software blits: format conversion, stretching, colour keys, raster operations, DXT and depth |
| `d3d7.cpp` | `IDirect3D7`, `IDirect3DDevice7`, `IDirect3DVertexBuffer7` |
| `d3d8.cpp` | `IDirect3D8` and its device, resources, swap chains, state blocks and shader handles |
| `vertex_processing.cpp` | CPU transform, lighting and clipping for `ProcessVertices` |

DirectDraw surfaces live in guest memory, so `Lock` pointers are stable. A surface that Direct3D 7 draws to has a Metal copy, and it is read back when the CPU next needs it. Showing a primary surface costs one CPU copy per frame.

Differences from Windows:

- 64-bit Windows does not expose Direct3D interfaces from `ddraw.dll`; ours answers `QueryInterface` for `IDirect3D7` and for textures. Wine's tests expect `E_NOINTERFACE` there.
- Immediate mode versions 1–3 (`IDirect3D`, `IDirect3D2`, `IDirect3D3`, execute buffers) are missing. So are overlays and `DDCAPS_BLTFOURCC`.
- `ProcessVertices` in the Direct3D 8 and 9 core is missing, and `AddDirtyRect` uploads the whole level.

| Test | Checks |
|---|---|
| `win64_m6_d3d8` | Direct3D 8 drawing, read back and compared by pixel |
| `win64_m6_ddraw` | DirectDraw blits, colour keys, palettes and flips, compared by pixel |
| `win64_m6_d3d7` | Direct3D 7 drawing into DirectDraw surfaces, 12,288 pixels |

All three run on both engines. `win64_m6_d3d8` and `win64_m6_d3d7` also write a whole mip chain through the pointer from locking level 0 and check every level, and so does `win64_m6_d3d9_pipeline`. Textures with guest lock memory (managed, system memory and scratch, including cubes and volumes) keep their levels in one block. Wine's `d3d9_test:visual` relies on that. With the earlier block per level it overran the heap and sometimes crashed.

Real programs (`tests/win64/corpus/apps.py`), measured on an uncommitted merge with `feat/app-compat` at `4aa0a897`, because each needs something that is only there. That merge did not yet have `cb79c846` (mip chains) and `79748d9a` (projected coordinates):

| Case | Needs from `feat/app-compat` | Result |
|---|---|---|
| `gzdoom-ddraw`, `gzdoom-ddraw-full` | `riched20.dll` for the startup log | GZDoom 2.1.1 plays Freedoom E1M1 through `IDirectDraw2`, windowed (958 presents) and in a fullscreen 8-bit mode with flips (1,097). A frame of each was inspected. An instruction limit ends both runs, hence exit code 125 |
| `vlc-ddraw` | windows on worker threads | VLC 3.0.21 `--vout directdraw` plays 8 s of video with its window decorations, 159 presents, exit 0 |

- **VirtualDub 1.10.4 x64** and **SDL 1.2.15 x64** run since `feat/media-dlls` (see [Sound, video and input](#sound-video-and-input-featmedia-dlls)).
- **Direct3D 8:** a web search found no x64 program that uses it, so only Wine's tests and our fixture cover it.

Wine units, failed/executed checks, JIT, one worker (`scripts/win64/winetest.py build-d3d/transmute-win64 -j 1 ddraw ddrawex d3d8 d3d9 amstream d3drm quartz`):

| Unit | Before | After |
|---|---:|---:|
| ddraw d3d | did not load | 0/252 |
| ddraw ddraw1 | did not load | 102/6,350 |
| ddraw ddraw2 | did not load | 111/6,664 |
| ddraw ddraw4 | did not load | 111/6,908 |
| ddraw ddraw7 | did not load | 173/34,741 |
| ddraw ddrawmodes | did not load | 0/496 |
| ddraw dsurface | did not load | 1/1,209 |
| ddraw refcount | did not load | 0/69 |
| ddraw visual | did not load | 1/255 |
| ddrawex ddrawex | skipped | 1/12 |
| ddrawex surface | skipped | 3/160 |
| d3d8 device | did not load | 95/56,870 |
| d3d8 stateblock | did not load | 0/9,283 |
| d3d8 visual | did not load | 22/143,658 |
| d3d9 d3d9ex | 275/2,876 | 236/2,640 |
| d3d9 device | 1,076/160,603 | 644/160,330 |
| d3d9 stateblock | 16/14,738 | 16/14,738 |
| d3d9 visual | 2,149/207,236 | 1,340/208,201 |

- `d3d9ex` executes 236 fewer checks because 33 resources with a pool or usage that Windows rejects are now rejected, so the test skips its checks on them.
- `amstream_test` had no `amstream.dll` then; it is clean since (see [media](#wine-units)). `d3drm_test` needs `d3drm.dll`.
- Most remaining `ddraw` and `d3d8` failures are focus, activation and window-message checks, the `E_NOINTERFACE` expectations above, and unsynchronised maps.

## Blender 5.3 and the cost of a service (`feat/blender`)

The official Windows x64 build of [Blender 5.3.1](https://download.blender.org/release/Blender5.3/) runs unmodified, without switches:

| Run | Result |
|---|---|
| `--version`, background Python | exit 0 |
| Background script: subdivided monkey, save `.blend`, export OBJ, Cycles 320×180 with 8 samples | exit 0, picture checked, Cycles 48.6 s |
| Window with the default scene, Vulkan backend, three `screen.screenshot` calls, quit | exit 0, 1936×1048, pictures checked |

The programs and the script live in the ignored `artifacts/win64/blender-full/` directory. The window is hidden, as for every guest.

### Services added

- `crt_apps.cpp`, `crt_complex.cpp`, `platform_apps.cpp` and `dbghelp.cpp` hold the CRT, `<complex.h>`, kernel and DbgHelp names that Blender, its Python and its USD libraries import.
- A standard handle redirected to a regular file answers the file services (`GetFileInformationByHandle`, `SetFilePointer` and so on), which Python requires at start.
- Both processor-information calls describe virtual caches with 64-byte lines.
- Not bound yet: `OleCreatePropertyFrame`, `VariantToString`.

### Vulkan application profiles

Blender 5 refuses a Vulkan device without `geometryShader`, which MoltenVK lacks. It uses geometry shaders only where `VK_KHR_fragment_shader_barycentric` is missing, and MoltenVK has that extension. `application_profiles` in `vulkan.cpp` therefore reports the feature to programs whose `VkApplicationInfo` names `Blender`, as GPU drivers do with their own profiles:

- one line on stderr names the profile and the feature,
- the feature is stripped again from `vkCreateDevice`,
- a pipeline with a geometry stage fails with `VK_ERROR_FEATURE_NOT_PRESENT` and a line on stderr.

Real geometry shaders are still missing for every other program.

### Service calls

Every service call used to compare its name with some forty tables, and one mutex guarded all of the process heap and all locks. Eight shader compiler threads in Blender spent three quarters of their time waiting for it.

- `Runtime::ServiceIndex` finds a service from its address without a lock.
- `Runtime::find_routes` evaluates the name predicates of `dispatch()` once, at registration. A new `*_export` or `supports` stage needs a `Route`.
- `HotServices` (`hot_services.cpp`) runs the most frequent services directly: locks, heap blocks, TLS and FLS slots, last error, memory and string primitives, math. An entry returns false to leave a case, failures included, to the ordinary way. `--trace` switches all of them off, so traces stay complete.
- `UserSync` (`user_sync.cpp`) holds critical sections, SRW locks, condition variables and address waits in 64 shards. A release wakes only the threads that can go on. It used to wake every waiting thread.
- `SmallHeap` (`small_heap.cpp`) serves process heap blocks up to 1,024 bytes from 64 KiB runs in 16 arenas. Larger blocks, other heaps and movable memory keep the old allocator.
- `win64_corpus_hot_paths` checks these under contention, with blocks freed by other threads and with strings that end at an inaccessible page.

`bench_services.exe` (built with the fixtures, not a test) prints nanoseconds per call. Three alternating pairs on the M1 with other work running, medians:

| Call | Before | After |
|---|---:|---:|
| Critical section, per call | 2,574 | 49 |
| SRW lock | 2,551 | 44 |
| `HeapAlloc`/`HeapFree` | 2,601 | 42 |
| `malloc`/`free`, eight threads, per thread | 20,171 | 107 |
| `memcpy` of 32 bytes | 1,153 | 47 |
| `strlen` | 1,523 | 42 |
| `pow` | 1,390 | 196 |
| `SetFilePointer` (routes only) | 3,667 | 842 |
| `PeekMessageW` (routes only) | 2,284 | 873 |

Blender from process start to its first screenshot, shader cache cleared, three alternating pairs: 248, 278, 236 s before and 53, 50, 57 s after. Fallback was zero with the new runner. What remains is mostly translated code and translation.

## Kernel, CRT, security and network services (`feat/core-gaps`)

This work went through Wine's units of the lower libraries and through the programs of `apps.py`, and added what stopped them. This section explains the parts that later work has to know.

### Where services live

Most new services are entries of `CoreOps` tables (`service_table.hpp`): a library, a name and a handler `Va(*)(Context&)`.

- `kernel32.dll` in a table also covers kernelbase and the API sets, `Nt*` also `Zw*`, and `crt` covers ucrtbase, msvcrt and msvcr120.
- A name has one owner. The runtime refuses to start when two tables hold the same name.
- A new file needs its table in `service_table.hpp`, in `find()` of `service_table.cpp` and in `cmake/TransmuteDarwinWin64.cmake`.
- **A handler that calls guest code in a loop must look at `x.t.exited`** after each `CoreOps::invoke` or `callback`, or a thread that ends inside the callback never leaves the loop.
- `with_state<State>(x,"key",fn)` holds state per process. `CoreOps::invoke` calls another service by name.

| Files (`src/win64/runtime`) | Contents |
|---|---|
| `kernel_apps`, `kernel_extra`, `base_apps`, `library_apps`, `memory_apps`, `resource_update` | kernel32: heaps and movable blocks, `UpdateResource`, INI files, views and placeholders, libraries as data files |
| `nt_files`, `nt_registry`, `mailslots`, `child_control` | ntdll files and registry, mailslots, contexts of children |
| `security`, `security_apps`, `advapi_apps`, `compat` | access control, trustees, LSA, credentials, event log, ETW, service control |
| `crt_multibyte`, `crt_services`, `crt_time`, `format`, `scan_input.inc` | the CRT's code pages, processes and pipes, dates, `printf` and `scanf` |
| `cng`, `capi`, `crypt_text`, `cert_keys`, `cert_store` | bcrypt, CryptoAPI and crypt32 over `host/darwin/crypto`, `number` and `key_pairs` |
| `locale`, `locales`, `collation`, `user_formats`, `time_zone` | languages, sort order, the user's formats, time zones |
| `http_client`, `http_apps`, `loopback`, `urls` | WinINet and WinHTTP |
| `ole_objects`, `ole_pictures`, `ole_monikers`, `ole_apps`, `com_bind` | OLE objects, pictures and fonts, monikers and the running object table |
| `shlwapi_text`, `survey_apps`, `icon_files` | shlwapi, single names found by the survey, icons in files |

### Rules by area

- **Images at a fixed base.** Only `IMAGE_FILE_RELOCS_STRIPPED` forbids moving an image. An image that has no relocation directory but lacks the flag simply has nothing to fix, and moves (ICU's data library in CopyQ).
- **Loader lock.** `PEB.LoaderLock` points to a critical section whose owner is the thread that runs an entry point or a TLS callback. Crashpad reads it.
- **Named pipes between processes.** `PipeDirectory` gives each serving process a socket `pipe-PROCESS-RANDOM` in the prefix. The name appears only once the socket listens. Others delete it only when that process has ended.
- **What the two ends of a named pipe share** is a page of memory (`PipeMeter`) that follows the socket between processes: bytes sent and taken, and whether the server has disconnected. `FlushFileBuffers` needs it, because a Unix socket does not tell its writer how much the other end has yet to read. It also gives the quotas: a write is in the socket at once, but finishes only when no more than the pipe's size lies before its end. In nonblocking mode a write is all or nothing. Cancelling a pending write does not take back its data, as Windows would.
- **After `DisconnectNamedPipe`** both ends get error 233 until the server listens again, and unread data is gone. Writing to a closed end gives 232, a pending write 109.
- **Image sections.** `SEC_IMAGE` (`image_layout.*`) lays out a program file for any machine, at its preferred address if that is free. Each view is a private copy with the protection of its sections; nothing is loaded or run.
- **Services have code.** A service is an address at `service_base`, and the runtime handles a jump to it. Programs also read, copy and overwrite the first bytes of system functions (MinHook, Detours, crash reporters). So each 16-byte slot holds a no-op and a jump to a second address of the same service, 128 MB higher. `VirtualQuery` reports an image there. A page of slots is run as real code only after `VirtualProtect` has made it writable (`Runtime::open_stubs`), so programs that hook nothing lose no speed. A copied prologue works because the second address is a service too.
- **`DuplicateHandle` with `DUPLICATE_CLOSE_SOURCE`** closes the source even when the call fails. Within a process and with the same access it keeps the value.
- **Waits.** `SleepEx`, the wait functions, completion ports, pipes and blocking Winsock calls all run queued APCs. Closing or `CancelSynchronousIo` ends a blocked pipe call.
- **Locks.** A slim lock has no owner: any thread may release it. Its word holds 1 while it is owned and 16*n+1 for n readers, and the program may write it. An ending thread abandons every mutex it owns, also one whose handles are closed but which another thread waits for. The two low bits of a handle are ignored. Pseudo handles work in the single waits only.
- **Children.** See "Objects shared by processes" below. A child receives the whole `STARTUPINFO`, with the C runtime's descriptors in `lpReserved2`.
- **Standard handles of a child** (`ProcessApi::launch`). With `STARTF_USESTDHANDLES` it gets the three values as given, or 0 without inheritance. Otherwise a console program gets copies of the parent's, and a program with windows gets them only by inheritance, and never those of a console. `DETACHED_PROCESS` gives 0, `CREATE_NEW_CONSOLE` the host's streams.
- **Memory.** `VirtualAlloc2`, `MapViewOfFile3` and `UnmapViewOfFile2` split, replace and coalesce placeholders. `HeapLock` keeps other threads out but does not wait for a heap call that is already running.
- **x87.** The control word starts at `0x27f` (53 bits), as on Windows x64.
- **Paths.** `..` above the root stays at the root. Byte locks reach 2^64-1.
- **Registry.** The file format is TRG6. 32-bit views, volatile keys, rename, copy and notification exist. `Wow6432Node\Classes` is an alias. Symbolic links and `HKEY_PERFORMANCE_DATA` do not exist.
- **Streams.** `_setmode(_O_U16TEXT)`, `_O_U8TEXT` and `ccs=` work (`Streams::unicode_mode`).
- **Time zones.** The guest uses the Mac's zone. `--time-zone NAME` or `TRANSMUTE_TIME_ZONE` takes an IANA or a Windows name; CTest sets UTC. `scripts/win64/generate-time-zones.py` writes the table from public CLDR and IANA data.
- **Locales.** `locales` knows the identifiers of MS-LCID. Formats and names come from the host's CLDR data. `collation::compare` and the sort keys use the host's ICU with tailoring for Windows' order: use it for sorted lists too. NTDLL's `toupper` leaves lone high bytes alone, because the ANSI code page is UTF-8.
- **Messages.** `messages.inc` holds texts of our own for system errors. Do not copy Microsoft's.
- **Crypto.** Session keys from a Diffie-Hellman agreement use a rule of our own. Key wrap blobs, TLS key derivation through CryptoAPI, CMS signing and PFX import are missing. ncrypt can be built on `key_pairs`.
- **HTTP.** With `--network private` the clients reach servers that listen inside the guest (`Loopback::dial`) and nothing else. Cookies live as long as the process. Basic authentication works; Digest, NTLM, HTTP caches, proxies and WebSockets do not.

### Objects shared by processes

`host/darwin/shared.*` keeps an arena for each prefix: a file that every runner of the prefix maps, with a table of processes and one of kernel objects. The first process clears it. It holds no guest memory.

- **One lock guards the arena**, for a few memory accesses at a time. When its holder dies, the next process takes it over. Never call guest code, wait or take another lock while you hold `Shared::Hold`.
- **Waits.** A process that waits for shared state sleeps on its own monitor. Whoever changes the state rings the bell of each process in `waiters`; a thread there wakes the monitor.
- **An object moves into the arena when it needs to**: at once if it has a name, else when a handle leaves the process (`promote`). It lives while some process has a share (`holders`), and also when a process ends without warning, because the others notice the death of its host process and clean up (`reap`).
- **A handle travels as a `Transfer`** (`handle_transfer.hpp`): its kind, its rights, the data its table wrote and host descriptors. `export_handle` and `import_handle` of `ThreadApi`, `ProcessApi`, `FileApi` and `NamedPipes` are the two ends. `CreateProcess` sends all inheritable handles, or those of `PROC_THREAD_ATTRIBUTE_HANDLE_LIST`, over the launch pipe; they keep their values. `Transfer::shared` names the arena's object, which the sender must `lend` to the receiver before its own handle can close.
- **Requests to another process** (`peer.hpp`, answered in `child_control.cpp`): `DuplicateHandle` in both directions, suspending threads, thread contexts, memory. A child answers on its link to the parent. Any other process opens a socket, its station, when somebody first asks for it.
- **Jobs live in the arena** with their members, so a job, its limits and `KILL_ON_JOB_CLOSE` survive the process that made it. Children join the jobs of their parent. Messages wait in the job until the process with the completion port takes them. Record the exit code (`condemn`) before you kill a process, because another one may notice the end first.
- **What does not travel:** completion ports, registry keys, tokens and sockets. A child misses such a handle.
- **Limit for tests.** `TRANSMUTE_MAX_PROCESSES` bounds the runners alive in one process group; beyond it `CreateProcess` fails with error 1450 and a message on stderr. It is off by default. CTest, `winetest.py` and `apps.py` set 64.
- **Fixtures of the corpus have no C runtime**, so `main` is the raw entry point and gets no `argc` and `argv`. Take the role of a child from `GetCommandLineA`, mark children through an environment variable, and end with an error when the role is unknown. A fixture that took its role from `argv` once started itself until the machine had no process left.

### Programs that belong to Windows

`system_tools.cpp` has a table of programs that others start by name. `install` writes a generated stub for each into a prefix with a system folder. The stub calls one service of the runtime, `TransmuteSystemTool`, with its index, and the tool itself is C++ that uses the same exports as a guest. To add a program, add a row and a function.

- `reg.exe`: add, delete, query, copy, export and import. `regedit.exe`: import (`/s`, `/i`), export (`/e`) and `/d`, without a window. Both read REGEDIT4 and version 5.00 files (`registry_tools.cpp`).
- Exports list values by name. Windows lists them in the order of creation, which our registry does not keep.
- Still missing: `cmd.exe`, `msiexec.exe`, `regsvr32.exe`, `rundll32.exe`, `taskkill.exe` and others.

### Debugging

- `--trace-children` traces the whole process tree. `--process-id N` fixes the first process id.
- `apps.py` has `FIRST_RUN_EVENTS` for windows that appear only in a new prefix, and `CLIENTS` for programs that serve other instances of themselves.

### Results

Wine units of the 27 libraries this work touched, 203 units, against the baseline above (`winetest.py -j 2`, 90 s each). The baseline file is not regenerated here:

| State | Before | After |
|---|---:|---:|
| clean | 30 | 45 |
| failed checks only | 52 | 66 |
| stopped at a missing service | 58 | 28 |
| crashed | 41 | 46 |
| skipped | 18 | 10 |
| timed out | 4 | 8 |

- **Clean now:** `advapi32:crypt`, `lsa`; `bcrypt`, `dssenh`, `rsaenh`; `crypt32:base64`; `kernel32:comm`, `drive`, `format_msg`; `msvcrt:time`; `ucrtbase:thread`; `ole32:hglobalstream`; `shlwapi:istream`, `string`, `thread`; `wininet:ftp`; `winmm:timer`. In the baseline eight of them stopped at a missing service or were skipped, three crashed, the others failed checks.
- **Run to the end now:** `advapi32:eventlog`; `crypt32:cert`; `kernel32:locale`, `process`, `profile`, `resource`, `sync`; `msvcrt:dir`, `misc`, `printf`; `ntdll:path`, `sync`; `oleaut32:olefont`, `olepicture`, `vartest`; `shlwapi:url`; `ucrtbase:file`, `string`; `userenv`; `wininet:url`.
- **More crashes and time-outs** come from units that used to stop, or to be skipped, before their first check. `ntdll:pipe` and `ntdll:reg` counted as clean or crashed with no check at all; `ntdll:pipe`, `kernel32:console`, `kernel32:virtual`, `msvcrt:file` and `winhttp:notification` now run until they wait for something that is missing. `kernel32:heap` needs 48 s alone and exceeds the limit on a busy machine.
- `kernel32:sync` runs some 400,000 checks, a number that varies, and fails 2,097. 2,000 of the failures come from one loop that suspends a running child process, which `SuspendThread` cannot do. 29 more come from object names made of `__FILE__`, which clang writes with backslashes for a Windows target. Windows refuses such names with `ERROR_PATH_NOT_FOUND` too. Building the tests with `-fno-file-reproducible` should avoid that; it is not tried.

All programs of `apps.py` that are on this machine end with code 0, in a new prefix. Three did not start before:

| Program | Before | Now |
|---|---|---|
| qView | stopped at `_Aligned_get_default_resource` | opens its window with an image, 1.0 s |
| Flameshot | stopped at `_Aligned_get_default_resource` | opens its configuration window, 1.7 s |
| CopyQ | "fixed PE base collision for icuuc.dll" | server and clients exchange clipboard items, 2.8 s; 80 of 80 repeats |
| Audacity | ended with 3 | opens its project window, 9.0 s |

### Text and pipes: what the crash reporters needed

Three errors were hidden because the programs still ended with 0.

- **Short conversion buffers.** `MultiByteToWideChar` and `WideCharToMultiByte` fail with `ERROR_INSUFFICIENT_BUFFER` but still write the characters that fit. Every ATL and MFC `CStringW(const char*)` depends on it: it measures with the terminator, converts into a buffer without room for it and ignores the error. Before, such strings were empty. MPC-HC's CrashRpt told so with "Generate new GUID".
- **Code pages.** `code_pages.cpp` builds tables for some 60 pages from CoreFoundation when they are first used; before, only 437, 1252, 20127 and UTF-8 existed. It has the lead bytes, the codes that several characters share, and similar characters unless `WC_NO_BEST_FIT_CHARS` is set. The ANSI and OEM page stays UTF-8.
- **A pipe that passes to a child.** The parent may close its handle and open the pipe by name before the child runs. The parent then keeps the name until the child has the instance (`lent` in `named_pipes.cpp`; `pulses` of the arena's ticket counts instances on their way). A read or transaction that began before `DisconnectNamedPipe` still gets what the server wrote. `GetFileInformationByHandleEx` answers for named pipes. With this, Crashpad's handler registers its client.

### Left to do

- `CreateRemoteThread` into a child, hard links.
- INF parsing in setupapi (102 names), most of rpcrt4 (150 names), msi, propsys, performance counters.
- The `WinHttp.WinHttpRequest` COM class.
- ntdll: `NtCreateMailslotFile`, directory change notification, debug objects, atom tables, timer queues.

## Sound, video and input (`feat/media-dlls`)

The multimedia DLLs of Windows, written from Microsoft's public documentation and the format specifications: Video for Windows, the ACM, AVIFile and winmm; DirectInput and XInput; DirectSound, XAudio2 and WASAPI; Media Foundation; DirectShow. Everything plays into the offline output and shows pictures in the guest's hidden windows. No host audio device, microphone or camera is opened, and game controllers only with `--controllers host`. [The test README](../tests/win64/multimedia/README.md) describes the output and the fixtures.

### Design

| Files in `src/win64/media/` | Contents |
|---|---|
| `core`, `registry`, `guest_file`, `media.hpp` | Exports, COM objects, events, threads and files. New exports go into a table `{library, name, function}` that `core.cpp` lists. They may belong to another DLL, and `Route::Media` finds them |
| `wave`, `winmm`, `mmio`, `mci`, `player`, `mpeg_clip` | winmm. `wave.hpp` is the one offline output that every API ends in |
| `midi`, `midi_synth` | One MIDI output with streams and MCI's sequencer: the DLS synthesizer of macOS (AudioToolbox), rendered into the offline output |
| `vfw`, `drawdib`, `mciwnd`, `capture`, `acm`, `avifile`, `avi`, `video_codecs`, `audio_codecs` | msvfw32, avicap32, msacm32, avifil32 and the codecs Windows installs: MS RLE, Video 1, uncompressed YUV; PCM, ADPCM, G.711, GSM 6.10 |
| `dinput` | One keyboard and one mouse, fed by the event script, the shown window and the guest's own `SendInput`. Exclusive use hides the pointer and keeps the messages of the device away |
| `controllers`, `controllers_host.mm`, `xinput`, `dinput_pad`, `joystick` | Game controllers, which XInput, DirectInput and winmm all show as an Xbox 360 pad |
| `dsound*`, `dsp.hpp` | DirectSound with its effects and 3D positions |
| `xaudio2`, `xapo`, `x3daudio` | XAudio2 2.7, 2.8 and 2.9 |
| `mmdevice`, `audio_client`, `audio_session`, `propsys` | WASAPI in shared mode, with loopback, and in exclusive mode |
| `mf_*`, `mfplay`, `transform`, `mp3_object`, `raster`, `sound` | Media Foundation: platform, source resolver, transforms, reader, writer, topologies, session, renderers, MFPlay |
| `container`, `mp4*`, `muxer`, `asf`, `h264`, `host_codec` | Files taken apart and put together. H.264, HEVC, AAC, MP3 and MPEG-1 go through VideoToolbox and AudioToolbox |
| `evr*` | The parts of the enhanced video renderer that programs replace or use alone: `evr_mixer` (an `IMFTransform` on Direct3D 9 surfaces), `evr_presenter` (owns the device and shows pictures on time), `evr_host` (joins the two for a renderer), `evr_surface` (samples on surfaces) |
| `ds*` | DirectShow: `ds.hpp` (pins and filters), graph, device enumeration, allocator, clock, splitters, decoders, renderers (sound, video, VMR 7 and 9, EVR), qedit, qcap, the DMO wrapper |
| `am*` | Multimedia streaming (amstream.dll): the object that programs open, its filter, and streams that fill DirectDraw surfaces or memory on request |
| `network_list` | The Network List Manager, which VLC and Qt ask for a connection |

Rules that are easy to break:

- **The Core lock.** One lock guards all objects during a service. It is released around every call into the guest and into kernel32, so check state again after one. Two such calls in a row are not atomic.
- **Released references.** Dropping a `Ptr` queues the `Release`. It runs at `x.settle()` or when the service ends. Settle before asking an allocator with one buffer for it again.
- **Guest files.** `GuestFile` passes an offset with every read and write. Several threads may use one file at a time.
- **The EVR.** Both renderers draw their pictures themselves until a program calls `InitializeRenderer` or names a part in the activation object. Then `EvrHost` feeds the mixer, passes clock changes on, and holds back the end of the stream until the presenter sends `EC_COMPLETE`. What the parts keep of the renderer is a small object of its own, so there is no circle of references.
- **Buffers with a type.** An allocator may attach a media type to a buffer, which the filter that fills it must follow: amstream hands out locked surfaces, which are top-down and as wide as their pitch. `OutputPin::deliver` moves the rows for pins that only copy, and transforms take the type as a change of format.
- **Tables.** An interface needs a name of its own for each method set. A DLL has to be in `system_library` in `core.cpp`.

`--audio paced` (the default) plays in real time, `--audio instant` completes buffers at once.

WASAPI's exclusive mode takes 16, 24 and 32 bit whole numbers in stereo at 44.1 to 192 kHz, as sound cards do; 16 bits at 44.1 kHz reach the output unchanged. The shortest period is 10 ms, the step of the engine. An exclusive stream ends the shared streams of its process (`AUDCLNT_E_DEVICE_INVALIDATED`, `OnSessionDisconnected`), but not winmm, DirectSound or streams of other processes. Nothing can be recorded except by loopback: there is no capture device, so macOS never asks for the microphone.

`--controllers none` (the default) connects no controller. `host` uses those of the Mac through GameController.framework. A file name connects what the file says, one line for each slot: `0 buttons=0x1000 lt=255 lx=-32768 wireless charge=2`, in the units of XInput. The file may change while the program runs, and motor speeds are appended to `FILE.motors`. Child processes inherit the option.

Raw input is in `gui/raw_input.hpp`. `Gui::observed` hands every action of a device to it and to DirectInput before any message is made. With `RIDEV_NOLEGACY`, or while a window has a device to itself in DirectInput, `enqueue` drops the messages; `GetAsyncKeyState` still follows the device. A host window that shows the guest (`--show-window`) reports movement as the mouse does and hides the pointer with the guest's, but does not hold it: movement ends where the pointer leaves the window.

Not there: force feedback and motors of real controllers, controllers as raw input (`RIM_TYPEHID`, which needs `hid.dll`), action maps for controllers, and the messages of `joySetCapture`. `--controllers host` was only run with no controller attached.

Changes outside `media/`:

- **Loader.** `LOAD_WITH_ALTERED_SEARCH_PATH` and `LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR` now also count for the libraries that the loaded one imports. LAV Filters did not load without this.
- **Registry.** A new prefix has `HKCR\Media Type`, with the patterns by which DirectShow recognises files. MPC-HC reads them itself. Prefixes made earlier get them when they are opened (registry format TRG6).
- **COM.** `CoIncrementMTAUsage`, the implicit multithreaded apartment and aggregation errors that are left to the class.
- **kernel32.** `__C_specific_handler`, `MapViewOfFile` rounding of its size to pages, `GetTempFileName` without a prefix, the debug information of `InitializeCriticalSectionEx`.
- **Others.** comctl32 ordinal 6, `newdev.dll`, `StringFromGUID2`, `capCreateCaptureWindow`, a null GUID or prefix where Windows allows one. msvcrt's `operator new` comes from the heap and throws `bad_alloc`.
- **Exceptions.** A callback of an unwind with `STATUS_UNWIND_CONSOLIDATE` runs with the target frame as its caller, so an exception thrown from a catch of a C++ runtime inside the program does not walk the dead frames again (DOSBox-X). An FH4 catch without a frame handler of its own is cleaned up by the function around it (foobar2000). `throw;` may be active in 64 catches at once.
- **Input of related threads.** Windows of two threads that are parent and child, or owner and owned, share focus, activation and capture as if by `AttachThreadInput` (SDL 1). In event scripts `wait MS` holds the next action back, and a thread that waits for one window gets the actions for it.
- **Consoles.** `CONIN$` and `CONOUT$` open with any disposition from 1 to 4.
- **C runtime.** `setvbuf` works on a stream in use (HandBrake).
- **Windows.** A new child window is linked to its siblings after `WM_NCCREATE`, so that MFC's splitter does not find itself while it is made.
- `runtime/multimedia.*` and `runtime/media_timers.*` are gone. `media/` replaces it.

### Fixtures

All are in `tests/win64/multimedia` and run under both engines. Each script makes its input, or decodes the output with a reader of its own.

| Test | What it proves |
|---|---|
| `win64_m6_multimedia` | exact PCM of waveOut, volume, loops, real time |
| `win64_m6_media_files` | WAV, ACM and AVI files, read back by the script; MCI and `PlaySound` |
| `win64_m6_media_mpeg` | MPEG-1 through MCI: every picture after seeks forwards, backwards and at random |
| `win64_m6_media_mp3` | the MP3 decoder as a DirectX media object, at two rates, and in MCI |
| `win64_m6_media_input` | DirectInput from the event script |
| `win64_m6_media_devices` | raw input with and without messages, exclusive mode, and made-up controllers in XInput, DirectInput and winmm |
| `win64_m6_media_foundation`, `codecs`, `record`, `play` | source resolver, transforms, reader and writer, session and MFPlay |
| `win64_m6_media_directshow` | playback, still picture, sample grabber, AVI capture |
| `win64_m6_media_web` | byte streams, films, songs and transmissions from a web server that the test starts on the loopback interface |
| `win64_m6_media_midi`, `win64_midi_tests` | notes, streams, callbacks and MCI on the MIDI output |
| `win64_m6_media_evr` | a presenter and a mixer of the program in the EVR, as a filter and as a media sink: every picture with its time |
| `win64_m6_media_amstream` | an AVI and an MPEG-1 film fetched picture by picture into a DirectDraw surface, with the sound played or fetched into memory |
| `win64_m6_media_dsound`, `xaudio2`, `wasapi` | the checksum of every frame that reaches the output |

### Programs

Survey cases (`python3 -B tests/win64/corpus/apps.py build-clr/transmute-win64 PREFIX NAME`), pinned in `fetch-survey.sh` (MPC-HC comes from the second survey batch):

| Program | Before | Now |
|---|---|---|
| VirtualDub 1.10.4 x64, `virtualdub`, `virtualdub-job` | did not start: msvfw32, msacm32 and avifil32 were missing | starts and ends, also on the first run. The job recompresses an AVI file and extracts its sound; all three files are checked |
| mpg123 1.32.10 `out123`, `out123-wave`, `out123-wasapi` | not run | one second of tone through winmm (44,111 frames) and WASAPI (44,100) |
| MPC-HC 2.3.7, `mpchc`, `mpchc-play` | not run with a film | plays an AVI file through LAV Filters and DirectShow: about 54,000 frames of sound, 16 presents |
| OpenMPT 1.31.15, `openmpt`, `openmpt-play` | stopped in `CSplitterWnd` | opens and closes, and opens a module. **Playing needs `WM_CHILDACTIVATE` for the shown MDI child**, which `feat/gui-apps` has; with an equivalent change here it played 732,942 frames |
| FFmpeg 9.1, `ffmpeg-encode`, `ffmpeg-mf`, `ffplay` | not run; `h264_mf` refused its input type | encodes H.264 and AAC with its own encoders and with Media Foundation's (PSNR 36 dB); ffplay shows and plays the film (15 presents, 44,641 frames) |
| mpv, `mpv-play`, `mpv-exclusive` | not run; stopped at `ole32!GetErrorInfo` | plays the film through Direct3D 9 and WASAPI, shared (43,659 frames) and exclusive (44,100) |
| HandBrake CLI, `handbrake-encode` | not run; stopped at `setvbuf` | encodes to MKV with x264 |
| VLC 3.0.24, `vlc-play` | not run with a film; stopped at `msvcrt!_wfindfirst` | plays the film (14 presents, 27,513 frames). It draws no text on the picture: DirectWrite gives it no stream for a font of the Mac |
| DOSBox-X, `dosboxx` | not run; an exception at the end | runs a DOS command that writes a file, and ends |
| ScummVM 2026.4.0 with Lure of the Temptress, `scummvm-lure` | not run | plays the intro: 312 presents, 872,739 frames |
| Chocolate Doom with Freedoom, `chocolate-doom` | not run; closing the window did nothing | 599 presents, 1,662,129 frames of music and effects |
| OpenTTD 16.0 with OpenMSX, `openttd` | not run; no music without MIDI | 1,677,832 frames of music |
| foobar2000 2.26.4, by hand | not run; stopped at `_set_purecall_handler`, later hung at the end of a song | plays WAV, MP3, FLAC and Ogg files, exit 0 |
| MPC-HC 2.8.7, by hand | not run | plays the film: 101 presents, 182,023 frames |
| OBS Studio 33.0.3, by hand | not run | does not start here for want of Direct3D 11 parts; starts with the runner of `feat/d3d11-12` |
| Kodi 21.3 | not run | does not start: `wsdapi.dll`, `CONCRT140`, names of MSVCP140, `pdh`, `IcmpSendEcho`, Direct3D 11 |
| VLC 3.0.21 with a WAV file, by hand | not run with sound | `--aout` directsound, waveout and mmdevice play all of it |
| SDL 1.2.15 with its directx driver, by hand | `dinput.dll` was missing | draws, plays through DirectSound and gets key and mouse events |

### Wine units

One worker, JIT.

| Program | In the first baseline | Now |
|---|---|---|
| avifil32 | stopped at `CreateEditableStream` | clean |
| msvfw32, msacm32, msrle32, iccvid | did not load | clean, but for mciwnd 4 of 87, msacm 1 of 4,550 and iccvid 1 of 54 |
| winmm | mci, mmio and wave stopped at a missing export; timer 46 of 65 failed | all ten clean |
| dsound | crashes | all six clean |
| dinput | did not load | dinput clean; device8, joystick8, hid, hotplug and force_feedback stop at `wintrust.dll!CryptCATOpen` |
| xinput1_3 | 11 of 91 failed | clean |
| mf, mfplat, mfplay, mfreadwrite, mfsrcsnk, rtworkq | did not load | clean, but for mf:transform (needs WMV and WMA) and mfplat:mfplat (needs `ID3D11Texture2D` from D3D11) |
| msdmo, dxva2, devenum, mp3dmod | did not load | clean |
| quartz | did not load | 13 of 17 clean; filtergraph 5 of 7,093, videorenderer 2 of 2,492, vmr7 22 of 3,075, vmr9 2 of 3,978 |
| qcap, qedit, qasf | did not load or skipped | clean, but for qedit:timeline (skipped) and qasf:asfreader (no ASF reader) |
| xaudio2_7, xaudio2_8 | skipped, did not load | clean |
| mmdevapi, netprofm | skipped or crashed | clean |
| evr | did not load | clean |
| amstream | did not load | clean (4,170 checks) |

What still fails belongs mostly to windows: the smallest width of a window (filtergraph), which window is on top or active (videorenderer, vmr7, vmr9), and flags of DirectDraw surfaces (vmr7).

### Windows Media codecs

ASF, the file format, has a public specification, and `asf.cpp` reads it. The codecs inside need a decoder of our own, as macOS has none: AudioToolbox lists no WMA among its formats and `AudioConverterNew` refuses the format tags 0x160 to 0x163, and VideoToolbox makes no session for WMV1, WMV2, WMV3 or WVC1 (tried on macOS 27, M1).

| Codec | Public specification | What a decoder would take |
|---|---|---|
| WMV 9 (`WMV3`) and VC-1 (`WVC1`) | SMPTE ST 421:2013 with its amendments, free at pub.smpte.org, about 500 pages. RP 227 and RP 228 describe the transport and the conformance streams | possible under the clean-room rule: Simple and Main profile first, then Advanced. Some 5,000 lines |
| WMV 7 and 8 (`WMV1`, `WMV2`), MS MPEG-4 | none | not possible from public documents |
| WMA 1 and 2 (0x160, 0x161), WMA Pro, WMA Lossless, WMA Voice | none. Microsoft documents the media types only | not possible from public documents. What others know of them comes from reverse engineering |

A film in WMV 9 nearly always has WMA sound, so a VC-1 decoder alone gives pictures without sound.

### Left to do

- **DirectShow:** `IAMTimeline`, the ASF reader and writer, more than one stream in the VMR and the EVR, overlays, MPEG-2 files, script interfaces (`IMediaControl::AddSourceFilter`, `get_FilterCollection`). `RenderFile` connects a null renderer that is already in the graph to the undecoded stream.
- **Media Foundation over HTTP:** `mf_http.cpp` makes requests through WinINet for http, https, httpd, httpsd and mms, keeps what has come in a temporary file without a name, and asks a server that can send parts for the part it needs. It loads nothing ahead of what is read, so `IMFByteStreamBuffering` is not offered. MPEG audio and AAC from a network are indexed as they play: their length comes from the Xing or VBRI header or from the size of the first frame. An ASF file is still read to its end when it is opened, and so is an MP4 file whose `moov` box comes last on a server without ranges. Shoutcast metadata and playlists (HLS, ASX) are not understood.
- **Media Foundation:** WMV and WMA, third-party byte stream handlers, HEVC in the MP4 writer. The sink writer never slows down its caller. The test programs mf and mfsrcsnk have races of their own, which show under load: mf.c:7633 closes a session and shuts its source down without waiting, and the timed-out wait in mfsrcsnk.c leaves a `BeginGetEvent` behind that can take the first event of the second start (lines 579 to 594). Delays of 30 to 50 ms in the test's favour or against it turn both on and off.
- **Sound:** capture in WASAPI other than by loopback, DirectMusic (dmusic, dmime, dmsynth, dmloader), `ISpatialAudioClient`, `IDeviceTopology`; WMA and XMA in XAudio2, its versions before 2.7 and XACT; reverb presets in DirectSound.
- **Input:** see the list under Design.
- **MCI:** no CD or recording device. There is no MIDI input.

## Current blockers and next steps

1. Expand process and thread control. Snapshots currently show this guest, live local threads and known direct children with primary-thread visibility. The suspended child regression first stopped at `CreateProcessW` with flags `0x08000404`. Guest threads now support nested `SuspendThread`/`ResumeThread` (maximum 127, `ERROR_SIGNAL_REFRAINED` beyond it), self-suspension, and `GetThreadContext`/`SetThreadContext` for the control, integer, segment and floating-point groups of the AMD64 `CONTEXT`. A suspended thread stops at a guest instruction boundary or inside a thread-API wait, and edits apply when the last suspension is released. Debug registers read as zero, `CONTEXT_XSTATE` is rejected, and a thread blocked in another native service (for example a pipe read) is reached only when that service returns.
2. Broaden graphics, COM and managed library support. Current CLI support is a subset of IL and BCL with unsigned sibling assemblies. The runtime has no managed finalization or resurrection. The C# collector tests are separate from native x64 JIT tests. File dialogs remain scripted without hooks or custom templates.
3. Broaden compatibility beyond the survey in `tests/win64/corpus/survey.py`. Add programs to `scripts/win64/fetch-survey.sh` and fix the first failure of each; `--trace` reports failed `GetProcAddress` lookups. Open items: a low-address layout for images without high-entropy ASLR, launching programs from outside the prefix with their real directory, the networking gaps listed above, and interactive console input.
4. Profile real application throughput. Warm JIT medians were 8.779% for ripgrep, 2.956% for SQLite and 3.182% for Node at `3437a35d`. Flat guest memory then made warm ripgrep 1.85–2.32×, SQLite 1.41× and Node 1.58× faster (see above). Next: inline SIMD memory operands and persist ordered translations. Reduce block dispatch, dynamic-code churn and VM overhead. Verify on older macOS releases and additional Apple Silicon models when available. Only one physical Apple M1 has been exercised.
5. Raise the [Wine conformance](#wine-conformance-tests) numbers. Start with the services listed in that section. Re-run the suite and refresh the baseline after each runtime change.

Blender 2.79b and 4.5.18 were only probed at startup from partial packages. Blender 5.3.1 replaces them (see above).

TCP is private to the guest process tree and UDP to the process unless `--network host` is given. WinVerifyTrust reports TRUST_E_PROVIDER_UNKNOWN when no provider is available. PAGE_TARGETS flags are guest metadata. Full CFG enforcement is open. An unsupported service reports status 125, a null guest exit code, the stopped PC and failed service.
