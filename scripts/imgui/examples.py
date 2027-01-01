"""Build pinned Dear ImGui Windows examples for FX or transmute-win64."""
import argparse
import concurrent.futures
import hashlib
import os
from pathlib import Path
import subprocess
import zipfile


VERSION = "1.93.1"
SHA256 = "46995be2b3185c6132491673635945b0b18b22a4d28f31ef0e6f331ac165a267"
CORE = ["imgui", "imgui_widgets", "imgui_draw", "imgui_tables", "imgui_demo"]
LIBS = {"null": [], "opengl3": ["opengl32"], "opengl2": ["opengl32"],
        "dx9": ["d3d9"], "dx10": ["d3d10", "d3dcompiler", "dxgi"],
        "dx11": ["d3d11", "d3dcompiler", "dxgi"], "dx12": ["d3d12", "d3dcompiler", "dxgi", "dxguid"]}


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


# The upstream examples run until someone closes their window. Keep their
# render loop and normal teardown, with a bounded hidden run for automation.
def make_example(src, backend, out):
    if backend == "null":
        return src / "examples/example_null/main.cpp"
    gl = backend.startswith("opengl")
    example = "opengl3" if gl else backend.replace("dx", "directx")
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
    elif backend == "dx9":
        text = once(text, "if (g_pD3D->CreateDevice(", "HRESULT creation = g_pD3D->CreateDevice(")
        text = once(text, "&g_pd3dDevice) < 0)", r'''&g_pd3dDevice);
    if (FAILED(creation)) printf("D3D9 CreateDevice failed %08lx\n", (unsigned long)creation);
    if (FAILED(creation))''')
        anchor = "HRESULT result = g_pd3dDevice->Present(nullptr, nullptr, nullptr, nullptr);"
        text = once(text, anchor, anchor + "\n        if (test && FAILED(result)) return 16;")
        anchor = "if (test && FAILED(result)) return 16;"
    else:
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


def build(root, src, toolchain, arch, backends, jobs):
    out = root / arch
    out.mkdir(exist_ok=True)
    cxx = toolchain / "bin" / (f"{arch}-w64-mingw32-clang++" + (".exe" if os.name == "nt" else ""))
    units = {name: src / (name + ".cpp") for name in CORE}
    for b in backends:
        units["example_" + b] = make_example(src, b, out)
        if b != "null":
            for name in ("imgui_impl_win32", "imgui_impl_" + b):
                units[name] = src / "backends" / (name + ".cpp")

    def compile_one(item):
        name, file = item
        subprocess.run([cxx, *compile_flags(src), "-c", file, "-o", out / (name + ".o")], check=True)

    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        list(pool.map(compile_one, units.items()))
    for b in backends:
        names = CORE + ["example_" + b]
        if b != "null":
            names += ["imgui_impl_win32", "imgui_impl_" + b]
        exe = out / f"example_{b}.exe"
        subprocess.run([cxx, "-static", *(out / (n + ".o") for n in names),
                        "-lgdi32", "-limm32", "-ldwmapi", *("-l" + lib for lib in LIBS[b]), "-o", exe], check=True)
        print(f"Built {exe}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--toolchain", type=Path, required=True, help="LLVM-MinGW native toolchain root")
    parser.add_argument("--arch", nargs="+", choices=("aarch64", "x86_64"), required=True)
    parser.add_argument("--backends", nargs="+", choices=LIBS, default=list(LIBS))
    parser.add_argument("--jobs", type=int, default=3)
    args = parser.parse_args()
    root = args.root.resolve()
    root.mkdir(exist_ok=True, parents=True)
    src = sources(root)
    for target in args.arch:
        build(root, src, args.toolchain.resolve(), target, args.backends, args.jobs)
