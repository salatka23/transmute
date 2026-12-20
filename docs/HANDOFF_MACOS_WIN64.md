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
