"""Build pinned Dear ImGui Windows examples for FX or transmute-win64."""
import argparse
import concurrent.futures
import hashlib
import os
from pathlib import Path
import re
import subprocess
import zipfile


VERSION = "1.93.1"
SHA256 = "46995be2b3185c6132491673635945b0b18b22a4d28f31ef0e6f331ac165a267"
CORE = ["imgui", "imgui_widgets", "imgui_draw", "imgui_tables", "imgui_demo"]
LIBS = {"null": [], "opengl3": ["opengl32"], "opengl2": ["opengl32"],
        "dx9": ["d3d9"], "dx10": ["d3d10", "d3dcompiler", "dxgi"],
        "dx11": ["d3d11", "d3dcompiler", "dxgi"], "dx12": ["d3d12", "d3dcompiler", "dxgi", "dxguid"]}
DEFAULT = list(LIBS)
LIBS.update(dx9on12=["d3d9"], vulkan=[])


def sources(root):
    archive = root / "imgui.zip"
    if not archive.exists():
        subprocess.run(["curl", "-fsSL", "--retry", "3", "--proto", "=https", "--proto-redir", "=https",
                        f"https://codeload.github.com/ocornut/imgui/zip/refs/tags/v{VERSION}",
                        "-o", archive], check=True)
    if hashlib.sha256(archive.read_bytes()).hexdigest() != SHA256:
        raise ValueError(f"unexpected Dear ImGui archive {archive}")
    with zipfile.ZipFile(archive) as z:
        z.extractall(root)
    return root / ("imgui-" + VERSION)


def once(text, before, after):
    if text.count(before) != 1:
        raise ValueError(f"expected a single {before!r}")
    return text.replace(before, after)


def dx_readback(backend):
    """Use a staging texture to check the actual back buffer before Present."""
    if backend.startswith("dx9"):
        return r'''if (test && frames == 3)
        {
            IDirect3DSurface9 *buffer = nullptr, *copy = nullptr;
            if (FAILED(g_pd3dDevice->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &buffer))) return 30;
            D3DSURFACE_DESC desc = {};
            if (FAILED(buffer->GetDesc(&desc))) return 31;
            if (desc.Format != D3DFMT_X8R8G8B8 && desc.Format != D3DFMT_A8R8G8B8) return 32;
            if (FAILED(g_pd3dDevice->CreateOffscreenPlainSurface(desc.Width, desc.Height, desc.Format,
                                                               D3DPOOL_SYSTEMMEM, &copy, nullptr))) return 33;
            if (FAILED(g_pd3dDevice->GetRenderTargetData(buffer, copy))) return 34;
            buffer->Release();
            D3DLOCKED_RECT map = {};
            if (FAILED(copy->LockRect(&map, nullptr, D3DLOCK_READONLY))) return 35;
            FILE* f = fopen("frame.rgba", "wb");
            if (!f || fwrite(&desc.Width, 4, 1, f) != 1 || fwrite(&desc.Height, 4, 1, f) != 1) return 36;
            unsigned* row = new unsigned[desc.Width];
            for (UINT y = desc.Height; y > 0; --y)
            {
                auto* src = (const unsigned*)((const unsigned char*)map.pBits + (y - 1) * map.Pitch);
                for (UINT x = 0; x < desc.Width; ++x)
                    row[x] = 0xff000000u | ((src[x] & 255) << 16) | (src[x] & 0xff00) | ((src[x] >> 16) & 255);
                if (fwrite(row, 4, desc.Width, f) != desc.Width) return 37;
            }
            delete[] row;
            if (fclose(f)) return 38;
            copy->UnlockRect();
            copy->Release();
        }
        '''
    dx11 = backend == "dx11"
    code = r'''
        if (test && frames == 3)
        {
            ID3D11Texture2D *buffer = nullptr, *copy = nullptr;
            if (FAILED(g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&buffer)))) return 21;
            D3D11_TEXTURE2D_DESC desc;
            buffer->GetDesc(&desc);
            if (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM) return 22;
            desc.Usage = D3D11_USAGE_STAGING;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            desc.BindFlags = desc.MiscFlags = 0;
            if (FAILED(g_pd3dDevice->CreateTexture2D(&desc, nullptr, &copy))) return 23;
            g_pd3dDeviceContext->CopyResource(copy, buffer);
            buffer->Release();
            D3D11_MAPPED_SUBRESOURCE map = {};
            if (FAILED(g_pd3dDeviceContext->Map(copy, 0, D3D11_MAP_READ, 0, &map))) return 24;
            FILE* f = fopen("frame.rgba", "wb");
            if (!f || fwrite(&desc.Width, 4, 1, f) != 1 || fwrite(&desc.Height, 4, 1, f) != 1) return 25;
            for (UINT y = desc.Height; y > 0; --y)
            {
                const auto* row = (const unsigned char*)map.pData + (y - 1) * map.RowPitch;
                if (fwrite(row, 4, desc.Width, f) != desc.Width) return 26;
            }
            if (fclose(f)) return 27;
            g_pd3dDeviceContext->Unmap(copy, 0);
            copy->Release();
        }'''
    if not dx11:
        code = (code.replace("D3D11", "D3D10").replace("MAPPED_SUBRESOURCE", "MAPPED_TEXTURE2D")
                .replace("g_pd3dDeviceContext->Map(copy, ", "copy->Map(")
                .replace("g_pd3dDeviceContext->Unmap(copy, ", "copy->Unmap(")
                .replace("g_pd3dDeviceContext->CopyResource", "g_pd3dDevice->CopyResource"))
    return code


# The upstream examples run until someone closes their window. Keep their
# render loop and normal teardown, with a bounded hidden run for automation.
def make_example(src, backend, out):
    if backend == "null":
        return src / "examples/example_null/main.cpp"
    gl = backend.startswith("opengl")
    example = "opengl3" if gl else backend.replace("dx", "directx").removesuffix("on12")
    text = (src / f"examples/example_win32_{example}/main.cpp").read_text(encoding="utf-8-sig")
    if backend == "opengl2":
        text = text.replace("opengl3", "opengl2").replace("OpenGL3", "OpenGL2")
    text = once(text, "int main(int, char**)\n{", r'''#include <stdio.h>
#include <string.h>
int main(int argc, char** argv)
{
    const bool test = argc == 2 && strcmp(argv[1], "--smoke") == 0;
    int frames = 0;
    if (test) { setvbuf(stdout, nullptr, _IONBF, 0); puts("startup"); }''')
    text = once(text, "::ShowWindow(hwnd, SW_SHOWDEFAULT);",
                """if (!hwnd) return 10;
    if (test) puts("device ready");
    else ::ShowWindow(hwnd, SW_SHOWDEFAULT);""")
    text = once(text, "bool done = false;", """bool done = false;
    if (test) { io.IniFilename = nullptr; puts("backends ready"); }""")
    text = once(text, "        ImGui::NewFrame();", """        if (test) io.DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();""")
    if gl:
        text = once(text, "glViewport(0, 0, g_Width, g_Height);", """if (test)
        {
            RECT client = {};
            if (!GetClientRect(hwnd, &client)) return 11;
            g_Width = client.right;
            g_Height = client.bottom;
        }
        glViewport(0, 0, g_Width, g_Height);""")
        text = once(text, "::SwapBuffers(g_MainWindow.hDC);", r'''if (test && frames == 3)
        {
            if (g_Width < 100 || g_Height < 100 || g_Width > 8192 || g_Height > 8192) return 12;
            const size_t count = (size_t)g_Width * g_Height;
            unsigned* pixels = new unsigned[count]();
            glReadPixels(0, 0, g_Width, g_Height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            if (glGetError() != GL_NO_ERROR) return 13;
            FILE* f = fopen("frame.rgba", "wb");
            if (!f || fwrite(&g_Width, 4, 1, f) != 1 || fwrite(&g_Height, 4, 1, f) != 1 ||
                fwrite(pixels, 4, count, f) != count || fclose(f)) return 14;
            delete[] pixels;
        }
        if (!::SwapBuffers(g_MainWindow.hDC) && test) return 15;
        // frame complete''')
        anchor = "// frame complete"
    elif backend == "vulkan":
        anchor = "FramePresent(wd);"
        text = once(text, anchor, anchor + "\n            if (test && g_SwapChainRebuild) continue;")
        anchor = "if (test && g_SwapChainRebuild) continue;"
    elif backend.startswith("dx9"):
        if backend == "dx9on12":
            # LLVM-MinGW does not include d3d9on12.h. This is the Windows SDK's
            # D3D9ON12_ARGS layout with a system-managed device and queues.
            text = once(text, "if ((g_pD3D = Direct3DCreate9(D3D_SDK_VERSION)) == nullptr)", r'''
    struct Override { BOOL enable; IUnknown* device; IUnknown* queues[2]; UINT count; UINT mask; };
    Override options = {TRUE};
    using Create = IDirect3D9* (WINAPI*)(UINT, Override*, UINT);
    auto create = reinterpret_cast<Create>(GetProcAddress(LoadLibraryW(L"d3d9.dll"), "Direct3DCreate9On12"));
    if (!create || !(g_pD3D = create(D3D_SDK_VERSION, &options, 1)))''')
        text = once(text, "if (g_pD3D->CreateDevice(", "HRESULT creation = g_pD3D->CreateDevice(")
        text = once(text, "&g_pd3dDevice) < 0)", r'''&g_pd3dDevice);
    if (FAILED(creation)) printf("D3D9 CreateDevice failed %08lx\n", (unsigned long)creation);
    if (FAILED(creation))''')
        anchor = "HRESULT result = g_pd3dDevice->Present(nullptr, nullptr, nullptr, nullptr);"
        text = once(text, anchor, dx_readback(backend) + anchor + "\n        if (test && FAILED(result)) return 16;")
        anchor = "if (test && FAILED(result)) return 16;"
    else:
        if backend in ("dx10", "dx11"):
            draw = f"ImGui_Impl{backend.upper()}_RenderDrawData(ImGui::GetDrawData());"
            text = once(text, draw, draw + dx_readback(backend))
        anchor = "g_SwapChainOccluded = (hr == DXGI_STATUS_OCCLUDED);"
        text = once(text, anchor, anchor + """
        if (test && FAILED(hr)) return 17;
        if (test) g_SwapChainOccluded = false;""")
        anchor = "if (test) g_SwapChainOccluded = false;"
    text = once(text, anchor, anchor + r'''
        if (test)
        {
            const ImDrawData* data = ImGui::GetDrawData();
            if (!data || !data->Valid || !data->TotalVtxCount || !data->TotalIdxCount) return 18;
            printf("frame=%d vertices=%d indices=%d\n", ++frames, data->TotalVtxCount, data->TotalIdxCount);
            done = frames == 4;
        }''')
    path = out / f"example_{backend}.cpp"
    path.write_text(text, encoding="utf-8")
    return path


def compile_flags(src):
    return ["-std=c++17", "-DNDEBUG", "-O1", "-I", src, "-I", src / "backends"]


def build(root, src, toolchain, arch, backends, jobs, vk_include=None, fx=None, guest_toolchain=None):
    out = root / arch
    out.mkdir(exist_ok=True)
    cxx = toolchain / "bin" / (f"{arch}-w64-mingw32-clang++" + (".exe" if os.name == "nt" else ""))
    units = {name: src / (name + ".cpp") for name in CORE}
    for b in backends:
        units["example_" + b] = make_example(src, b, out)
        if b != "null":
            for name in ("imgui_impl_win32", "imgui_impl_" + b.removesuffix("on12")):
                units[name] = src / "backends" / (name + ".cpp")

    if "vulkan" in backends:
        # Generate imports only. The actual loader and driver come from the host.
        dlltool = cxx.with_name(cxx.name.replace("clang++", "dlltool"))
        symbols = set()
        for name in ("example_vulkan", "imgui_impl_vulkan"):
            symbols.update(re.findall(r"\b(vk[A-Z]\w+)\s*\(", units[name].read_text(encoding="utf-8")))
        definition = out / "vulkan.def"
        definition.write_text("LIBRARY vulkan-1.dll\nEXPORTS\n" + "\n".join(sorted(symbols)) + "\n")
        subprocess.run([dlltool, "-d", definition, "-l", out / "libvulkan.a"], check=True)

    def command(name, file, dest):
        flags = compile_flags(src)
        if name.endswith("_vulkan"):
            flags += ["-I", vk_include]
        return [*flags, "-c", file, "-o", dest / (name + ".o")]

    def compile_one(item):
        subprocess.run([cxx, *command(*item, out)], check=True)

    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        list(pool.map(compile_one, units.items()))
    objects = out
    if fx and arch == "aarch64":
        objects = out / "guest-objects"
        objects.mkdir(exist_ok=True)
        for name, file in units.items():
            path = objects / (name + ".o")
            path.unlink(missing_ok=True)
            subprocess.run([fx, "--cache-dir", root / "cache", "--", guest_toolchain / "bin/clang-23.exe",
                            *command(name, file, objects)], check=True, timeout=360)
            if path.read_bytes() != (out / path.name).read_bytes():
                raise ValueError(f"translated compiler output differs for {name}")
            print(f"FX Clang matched {name}", flush=True)
    for b in backends:
        names = CORE + ["example_" + b]
        if b != "null":
            names += ["imgui_impl_win32", "imgui_impl_" + b.removesuffix("on12")]
        exe = out / f"example_{b}.exe"
        extra = [out / "libvulkan.a"] if b == "vulkan" else []
        subprocess.run([cxx, "-static", *(objects / (n + ".o") for n in names), *extra,
                        "-lgdi32", "-limm32", "-ldwmapi", *("-l" + lib for lib in LIBS[b]), "-o", exe], check=True)
        print(f"Built {exe}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--toolchain", type=Path, required=True, help="LLVM-MinGW native toolchain root")
    parser.add_argument("--arch", nargs="+", choices=("aarch64", "x86_64"), required=True)
    parser.add_argument("--backends", nargs="+", choices=LIBS, default=DEFAULT)
    parser.add_argument("--vulkan-include", type=Path, help="directory containing vulkan/vulkan.h")
    parser.add_argument("--fx", type=Path, help="compile every ARM64 object again under FX, compare and link it")
    parser.add_argument("--guest-toolchain", type=Path, help="ARM64 LLVM-MinGW root for --fx")
    parser.add_argument("--jobs", type=int, default=3)
    args = parser.parse_args()
    if "vulkan" in args.backends and not args.vulkan_include:
        parser.error("vulkan requires --vulkan-include")
    if args.fx and (not args.guest_toolchain or "aarch64" not in args.arch):
        parser.error("--fx needs --guest-toolchain and --arch aarch64")
    root = args.root.resolve()
    root.mkdir(exist_ok=True, parents=True)
    src = sources(root)
    for target in args.arch:
        build(root, src, args.toolchain.resolve(), target, args.backends, args.jobs,
              args.vulkan_include, args.fx, args.guest_toolchain)
