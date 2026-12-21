# Managed AMD64 PE execution

An AMD64 PE32+ image can contain Common Language Infrastructure (CLI) metadata as well as native machine code. A normal entry stub runs on the selected x64 engine and calls the guest `mscoree!_CorExeMain` service. A pure IL image with no native entry can enter the managed engine directly. The runtime reads the CLI directory from the already mapped guest image.

The ARM64 host interprets Common Intermediate Language (CIL) in both x64 engine modes. The x64 counters cover native stubs, P/Invoke targets and other x64 code. Use `managed_instructions`, `managed_methods` and `managed_native_calls` to distinguish those paths. The engine does not load a host CLR.

## Reproduce

From the repository root with the Win64 fixture toolchain available, run

```sh
cmake -S . -B build-managed -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DTRANSMUTE_DARWIN_WIN64=ON -DBUILD_TESTING=ON
cmake --build build-managed -j 1
ctest --test-dir build-managed --output-on-failure -R 'win64_(.*managed|csharp_.*)'
build-managed/transmute-win64 --engine jit --stats --prefix build-managed/guest \
  build-managed/fixtures/managed/managed.exe 6
```

The last command returns 42. Its three output lines are `Transmute λ 91`, `127` and `720`. The middle line is the result of a six-argument call into a separately compiled x64 DLL. Replace `jit` with `interp` to check the native portions with the x64 interpreter. The companion `managed-direct.exe` exercises the entry path without an x64 startup stub.

The Python fixture writer in [scripts/win64/managed](../../../scripts/win64/managed/) builds the metadata, heaps and method bodies from owned test inputs. This suite runs with Clang, LLD and Python. Optional C# cases use an isolated open-source ARM64 Mono compiler and reference runner provided by [bootstrap-mcs.sh](../../../scripts/win64/bootstrap-mcs.sh). They skip with code 77 if the compiler is absent. Each case compiles a fresh x64 PE with optimization on and off, checks the reference process, then runs the untouched image through each guest engine. An adjacent JSON file can also supply known exit codes, stdout and persisted UTF-8 bytes.

## Execution boundaries

- [metadata.cpp](metadata.cpp) parses CLI metadata tables, token indexes, signatures, field data, local variables, exception handlers and method bodies. Instruction boundaries are checked before branches and exception transfers.
- [binding.cpp](binding.cpp) resolves references to a bounded set of framework intrinsics or an unsigned sibling assembly with matching identity. The runtime owns path resolution and pins mapped pure IL library images. A CIL type or member token is local to its image.
- [managed.cpp](managed.cpp) interprets typed stack values, manages guest frames and handles CIL exceptions. Object IDs and managed addresses are checked references. Host pointers are never exposed as managed object addresses.
- [diagnostics.inc](diagnostics.inc) records managed method names, argument types and IL offsets from live frames during exception search. A rethrow preserves the original throw site. Formatting a caught exception includes its inner chain and the managed trace, with no host stack addresses.
- [heap.cpp](heap.cpp) traces managed roots, including interior references, active calls and suspended state. Its nonmoving single-generation collector supports short weak references. Byte arrays use one byte per element. A reference to a byte keeps the backing array live across collection. The 64 MiB ceiling covers accounted objects, payloads and retained type state. Heap statistics describe managed storage rather than process RSS.
- [marshal.inc](marshal.inc) serializes supported P/Invoke values. The Win64 runtime resolves guest symbols, allocates bounded scratch in guest memory and restores the stack on return. All file and path operations use the process's guest namespace.

This is a subset of [ECMA-335](https://ecma-international.org/publications-and-standards/standards/ecma-335/). It has no installed framework search, mixed-mode CLR loader, finalizer thread or general managed JIT. Framework operations are implemented individually. Unsupported operations should retain method-token and IL-offset diagnostics. Treat successful tests as evidence for those paths only. The runner is intended for trusted programs and disposable guest prefixes.
