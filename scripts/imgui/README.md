# Dear ImGui translation checks

These scripts build [Dear ImGui 1.93.1](https://github.com/ocornut/imgui/releases/tag/v1.93.1)
for Windows. They keep the sources, object files and executables outside the source tree.
Use a dedicated scratch directory for `--root`. The build verifies the source archive against
a pinned SHA-256 digest and unpacks it on every invocation.

## Windows x64

Use Python 3.9 or newer, a Release build of `transmute-fx` and the UCRT
[LLVM-MinGW 20261215](https://github.com/mstorsjo/llvm-mingw/releases/tag/20261215)
toolchains for Windows x86_64 and aarch64. The optional Vulkan build uses the include
directory from [Vulkan-Headers 1.4.357](https://github.com/KhronosGroup/Vulkan-Headers/tree/v1.4.357)
and requires a Windows Vulkan driver to run. The paths below assume both toolchains
and Vulkan-Headers were unpacked under `artifacts/imgui`.

```powershell
$root = "$PWD\artifacts\imgui"
$fx = "$PWD\build-fx\Release\transmute-fx.exe"
$native = "$root\llvm-mingw-20261215-ucrt-x86_64"
$guest = "$root\llvm-mingw-20261215-ucrt-aarch64"
$backends = "null", "opengl3", "opengl2", "dx9", "dx9on12", "dx10", "dx11", "dx12", "vulkan"
python -B scripts/imgui/examples.py --root $root --toolchain $native --arch aarch64 x86_64 `
    --fx $fx --guest-toolchain $guest --backends $backends --vulkan-include "$root\Vulkan-Headers\include"
python -B scripts/imgui/run.py --root $root --toolchain $native --guest-toolchain $guest `
    --fx $fx --backends $backends
```

The native compiler produces both architectures. With `--fx` the build additionally
compiles **every** ARM64 translation unit with the Windows ARM64 compiler under FX,
checks each COFF object against its cross-compiled counterpart byte for byte, and
links the objects produced under FX. Linking uses native LLVM-MinGW. The run script
also checks the guest compiler by compiling, linking and running the null example
in a fresh working directory.

For an interactive session, omit `--smoke` when invoking a graphical program.

```powershell
& $fx -- "$root\aarch64\example_dx11.exe"
& "$root\x86_64\example_dx11.exe"
```

## Apple Silicon

The [dedicated workflow](../../.github/workflows/macos-win64-imgui.yml) runs on
`perf/imgui` or by manual dispatch. The general performance workflow excludes this
branch. The job cross-compiles the x86_64 suite with native LLVM-MinGW and runs
each PE under `transmute-win64`. It also runs the x86_64 Windows `clang-23.exe`
directly under translation to compile the null example and all eight translation
units of the D3D9 application. It checks the COFF machine type, links with the
native cross-linker and runs each resulting executable through the translator.
The host and guest source paths differ, so the byte comparison on this path is
informational. The default suite excludes the optional Vulkan and D3D9-on-12 paths.

## What the tests check

* The upstream null example prints all 20 frame numbers and destroys its context.
* The graphical examples use the upstream Win32 main loops. The OpenGL 2 variant
  substitutes the upstream OpenGL 2 renderer in the Win32 OpenGL 3 example.
  The D3D9-on-12 variant explicitly requests the Windows D3D9-on-12 device.
* Automated runs keep the window hidden, supply a fixed 1/60 s input delta and
  require lifecycle markers, four frames of nonempty draw data, presentation and
  clean exit without silent device-loss/reset loops.
  The FPS text in captured frames reflects that fixed input. It measures no speed.
* All eight graphical backends (OpenGL 2/3, D3D9, D3D9-on-12, D3D10/11/12 and
  Vulkan) read back the final rendered framebuffer before presentation via real
  GPU staging/readback resources. The runner checks size, color diversity, clear
  color/channel order, UI layout orientation, writes lossless PNGs, and on
  Windows compares each translated frame pixel-for-pixel with its native x64
  reference.
* See `reports/fx` or `reports/win64` under the selected root for JSON, logs and
  captures. A failing case sets a nonzero exit status after the rest run.
