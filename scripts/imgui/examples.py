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
    """Use a staging texture/buffer to check the actual back buffer before Present."""
    if backend.startswith("dx9"):
        return r'''if (test && frames == 3)
        {
            IDirect3DSurface9 *buffer = nullptr, *copy = nullptr;
            if (FAILED(g_pd3dDevice->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &buffer))) return 30;
            D3DSURFACE_DESC desc = {};
            if (FAILED(buffer->GetDesc(&desc))) { buffer->Release(); return 31; }
            if ((desc.Format != D3DFMT_X8R8G8B8 && desc.Format != D3DFMT_A8R8G8B8) ||
                desc.Width < 100 || desc.Height < 100 || desc.Width > 8192 || desc.Height > 8192)
            {
                buffer->Release();
                return 32;
            }
            if (FAILED(g_pd3dDevice->CreateOffscreenPlainSurface(desc.Width, desc.Height, desc.Format,
                                                               D3DPOOL_SYSTEMMEM, &copy, nullptr)))
            {
                buffer->Release();
                return 33;
            }
            if (FAILED(g_pd3dDevice->GetRenderTargetData(buffer, copy)))
            {
                copy->Release();
                buffer->Release();
                return 34;
            }
            buffer->Release();
            D3DLOCKED_RECT map = {};
            if (FAILED(copy->LockRect(&map, nullptr, D3DLOCK_READONLY))) { copy->Release(); return 35; }
            FILE* f = fopen("frame.rgba", "wb");
            if (!f || fwrite(&desc.Width, 4, 1, f) != 1 || fwrite(&desc.Height, 4, 1, f) != 1)
            {
                if (f) fclose(f);
                copy->UnlockRect();
                copy->Release();
                return 36;
            }
            unsigned* row = new unsigned[desc.Width];
            for (UINT y = desc.Height; y > 0; --y)
            {
                auto* src = (const unsigned*)((const unsigned char*)map.pBits + (y - 1) * map.Pitch);
                for (UINT x = 0; x < desc.Width; ++x)
                    row[x] = 0xff000000u | ((src[x] & 255) << 16) | (src[x] & 0xff00) | ((src[x] >> 16) & 255);
                if (fwrite(row, 4, desc.Width, f) != desc.Width)
                {
                    delete[] row;
                    fclose(f);
                    copy->UnlockRect();
                    copy->Release();
                    return 37;
                }
            }
            delete[] row;
            copy->UnlockRect();
            copy->Release();
            if (fclose(f)) return 38;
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
            if (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM ||
                desc.Width < 100 || desc.Height < 100 || desc.Width > 8192 || desc.Height > 8192)
            {
                buffer->Release();
                return 22;
            }
            desc.Usage = D3D11_USAGE_STAGING;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            desc.BindFlags = desc.MiscFlags = 0;
            if (FAILED(g_pd3dDevice->CreateTexture2D(&desc, nullptr, &copy))) { buffer->Release(); return 23; }
            g_pd3dDeviceContext->CopyResource(copy, buffer);
            buffer->Release();
            D3D11_MAPPED_SUBRESOURCE map = {};
            if (FAILED(g_pd3dDeviceContext->Map(copy, 0, D3D11_MAP_READ, 0, &map))) { copy->Release(); return 24; }
            FILE* f = fopen("frame.rgba", "wb");
            if (!f || fwrite(&desc.Width, 4, 1, f) != 1 || fwrite(&desc.Height, 4, 1, f) != 1)
            {
                if (f) fclose(f);
                g_pd3dDeviceContext->Unmap(copy, 0);
                copy->Release();
                return 25;
            }
            for (UINT y = desc.Height; y > 0; --y)
            {
                const auto* row = (const unsigned char*)map.pData + (y - 1) * map.RowPitch;
                if (fwrite(row, 4, desc.Width, f) != desc.Width)
                {
                    fclose(f);
                    g_pd3dDeviceContext->Unmap(copy, 0);
                    copy->Release();
                    return 26;
                }
            }
            g_pd3dDeviceContext->Unmap(copy, 0);
            copy->Release();
            if (fclose(f)) return 27;
        }'''
    if not dx11:
        code = (code.replace("D3D11", "D3D10").replace("MAPPED_SUBRESOURCE", "MAPPED_TEXTURE2D")
                .replace("g_pd3dDeviceContext->Map(copy, ", "copy->Map(")
                .replace("g_pd3dDeviceContext->Unmap(copy, ", "copy->Unmap(")
                .replace("g_pd3dDeviceContext->CopyResource", "g_pd3dDevice->CopyResource"))
    return code


def dx12_readback_block():
    """Record a GPU->CPU readback copy of the rendered back buffer before Present."""
    return r'''ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), g_pd3dCommandList);
        ID3D12Resource* readback = nullptr;
        D3D12_RESOURCE_DESC readback_desc = {};
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT readback_footprint = {};
        UINT64 readback_total = 0;
        if (test && frames == 3)
        {
            readback_desc = g_mainRenderTargetResource[backBufferIdx]->GetDesc();
            if (readback_desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM ||
                readback_desc.Width < 100 || readback_desc.Width > 8192 ||
                readback_desc.Height < 100 || readback_desc.Height > 8192)
            {
                printf("D3D12 unexpected backbuffer desc fmt=%u %llux%u\n",
                       (unsigned)readback_desc.Format, (unsigned long long)readback_desc.Width, (unsigned)readback_desc.Height);
                return 41;
            }
            UINT num_rows = 0;
            UINT64 row_size = 0;
            g_pd3dDevice->GetCopyableFootprints(&readback_desc, 0, 1, 0, &readback_footprint,
                                                &num_rows, &row_size, &readback_total);
            if (num_rows != readback_desc.Height || row_size < readback_desc.Width * 4 ||
                readback_footprint.Footprint.RowPitch < (UINT)(readback_desc.Width * 4) || readback_total == 0 ||
                readback_footprint.Offset + (UINT64)(readback_desc.Height - 1) * readback_footprint.Footprint.RowPitch +
                (UINT64)readback_desc.Width * 4 > readback_total)
                return 41;
            D3D12_HEAP_PROPERTIES heap_props = {};
            heap_props.Type = D3D12_HEAP_TYPE_READBACK;
            heap_props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
            heap_props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
            heap_props.CreationNodeMask = 1;
            heap_props.VisibleNodeMask = 1;
            D3D12_RESOURCE_DESC buf_desc = {};
            buf_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            buf_desc.Alignment = 0;
            buf_desc.Width = readback_total;
            buf_desc.Height = 1;
            buf_desc.DepthOrArraySize = 1;
            buf_desc.MipLevels = 1;
            buf_desc.Format = DXGI_FORMAT_UNKNOWN;
            buf_desc.SampleDesc.Count = 1;
            buf_desc.SampleDesc.Quality = 0;
            buf_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            buf_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
            HRESULT rb_hr = g_pd3dDevice->CreateCommittedResource(
                &heap_props, D3D12_HEAP_FLAG_NONE, &buf_desc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback));
            if (FAILED(rb_hr) || !readback)
            {
                printf("D3D12 CreateCommittedResource readback failed %08lx\n", (unsigned long)rb_hr);
                return 42;
            }
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
            g_pd3dCommandList->ResourceBarrier(1, &barrier);
            D3D12_TEXTURE_COPY_LOCATION dst_loc = {};
            dst_loc.pResource = readback;
            dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst_loc.PlacedFootprint = readback_footprint;
            D3D12_TEXTURE_COPY_LOCATION src_loc = {};
            src_loc.pResource = g_mainRenderTargetResource[backBufferIdx];
            src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src_loc.SubresourceIndex = 0;
            g_pd3dCommandList->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
            g_pd3dCommandList->ResourceBarrier(1, &barrier);
        }
        else
        {
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
            g_pd3dCommandList->ResourceBarrier(1, &barrier);
        }
        HRESULT close_hr = g_pd3dCommandList->Close();
        if (test && FAILED(close_hr))
        {
            if (readback) readback->Release();
            printf("D3D12 CommandList Close failed %08lx\n", (unsigned long)close_hr);
            return 43;
        }

        g_pd3dCommandQueue->ExecuteCommandLists(1, (ID3D12CommandList* const*)&g_pd3dCommandList);
        HRESULT sig_hr = g_pd3dCommandQueue->Signal(g_fence, ++g_fenceLastSignaledValue);
        if (test && FAILED(sig_hr))
        {
            if (readback) readback->Release();
            printf("D3D12 CommandQueue Signal failed %08lx\n", (unsigned long)sig_hr);
            return 44;
        }
        frameCtx->FenceValue = g_fenceLastSignaledValue;
        if (readback)
        {
            if (FAILED(g_fence->SetEventOnCompletion(g_fenceLastSignaledValue, g_fenceEvent)) ||
                !WaitForObjects(&g_fenceEvent, 1))
            {
                readback->Release();
                return 44;
            }
            void* mapped = nullptr;
            D3D12_RANGE read_range = { 0, (SIZE_T)readback_total };
            D3D12_RANGE written_range = { 0, 0 };
            if (FAILED(readback->Map(0, &read_range, &mapped)) || !mapped)
            {
                readback->Release();
                return 45;
            }
            UINT width = (UINT)readback_desc.Width;
            UINT height = readback_desc.Height;
            FILE* f = fopen("frame.rgba", "wb");
            if (!f || fwrite(&width, 4, 1, f) != 1 || fwrite(&height, 4, 1, f) != 1)
            {
                if (f) fclose(f);
                readback->Unmap(0, &written_range);
                readback->Release();
                return 46;
            }
            for (UINT y = height; y > 0; --y)
            {
                const auto* row = (const unsigned char*)mapped + readback_footprint.Offset +
                                  (SIZE_T)(y - 1) * readback_footprint.Footprint.RowPitch;
                if (fwrite(row, 4, width, f) != width)
                {
                    fclose(f);
                    readback->Unmap(0, &written_range);
                    readback->Release();
                    return 47;
                }
            }
            readback->Unmap(0, &written_range);
            readback->Release();
            if (fclose(f)) return 48;
        }'''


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
        # The fixed-function renderer needs the legacy context. The GL3
        # example otherwise upgrades it to a core profile on a 2.1 driver.
        start = text.index("    // Get context version\n")
        end = text.index("\n    return true;\n}\n\nvoid CleanupDeviceWGL", start)
        text = text[:start] + "    g_hRC = tempRC;\n" + text[end:]
    elif backend == "opengl3":
        # OpenGL 3.2 core implementations can require GLSL 1.50. Keep the
        # backend's default on drivers that only support GL 3.0 or 3.1.
        text = once(text, "ImGui_ImplOpenGL3_Init();", r'''int gl_major = 0, gl_minor = 0;
    const auto* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    if (version) sscanf_s(version, "%d.%d", &gl_major, &gl_minor);
    if (!ImGui_ImplOpenGL3_Init(gl_major > 3 || (gl_major == 3 && gl_minor >= 2) ? "#version 150" : nullptr))
        return 14;''')
    text = once(text, "#include <tchar.h>", r'''#include <tchar.h>
#include <stdio.h>
#include <string.h>
[[maybe_unused]] static bool g_SmokeTest = false;
[[maybe_unused]] static int g_SmokeError = 0;''')
    text = once(text, "int main(int, char**)\n{", r'''int main(int argc, char** argv)
{
    const bool test = argc == 2 && strcmp(argv[1], "--smoke") == 0;
    g_SmokeTest = test;
    int frames = 0;
    if (test) { setvbuf(stdout, nullptr, _IONBF, 0); puts("startup"); }''')
    text = once(text, ", nullptr, nullptr, wc.hInstance, nullptr);", r''', nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd)
    {
        if (test) printf("CreateWindowW failed err=%lu\n", (unsigned long)::GetLastError());
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 10;
    }''')
    if backend.startswith("dx"):
        text = once(text, """        CleanupDeviceD3D();
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);""", """        CleanupDeviceD3D();
        ::DestroyWindow(hwnd);
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);""")
    clear_resize = "if (test) { g_ResizeWidth = g_ResizeHeight = 0; }\n    " if backend in ("dx9", "dx9on12", "dx10", "dx11") else ""
    text = once(text, "::ShowWindow(hwnd, SW_SHOWDEFAULT);",
                clear_resize + """if (test) puts("device ready");
    else ::ShowWindow(hwnd, SW_SHOWDEFAULT);""")
    text = once(text, "bool done = false;", """bool done = false;
    if (test) { io.IniFilename = nullptr; puts("backends ready"); }""")
    text = once(text, "        ImGui::NewFrame();", """        if (test) io.DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();""")
    if gl:
        text = once(text, "wglMakeCurrent(g_MainWindow.hDC, g_hRC);",
                    "if (!wglMakeCurrent(g_MainWindow.hDC, g_hRC) && test) return 11;")
        text = once(text, "ImGui_ImplWin32_InitForOpenGL(hwnd);",
                    "if (!ImGui_ImplWin32_InitForOpenGL(hwnd) && test) return 11;")
        if backend == "opengl2":
            text = once(text, "ImGui_ImplOpenGL2_Init();",
                        "if (!ImGui_ImplOpenGL2_Init() && test) return 11;")
        text = once(text, """        if (::IsIconic(hwnd))
        {
            ::Sleep(10);
            continue;
        }""", """        if (::IsIconic(hwnd))
        {
            if (test) return 19;
            ::Sleep(10);
            continue;
        }""")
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
            if (glGetError() != GL_NO_ERROR) { delete[] pixels; return 13; }
            FILE* f = fopen("frame.rgba", "wb");
            if (!f || fwrite(&g_Width, 4, 1, f) != 1 || fwrite(&g_Height, 4, 1, f) != 1 ||
                fwrite(pixels, 4, count, f) != count || fclose(f)) { delete[] pixels; return 14; }
            delete[] pixels;
        }
        if (!::SwapBuffers(g_MainWindow.hDC) && test) return 15;
        // frame complete''')
        anchor = "// frame complete"
    elif backend == "vulkan":
        text = once(text, "static bool                     g_SwapChainRebuild = false;",
                    """static bool                     g_SwapChainRebuild = false;
static bool                     g_CaptureFrame = false;
static bool                     g_CaptureDone = false;""")
        text = once(text, "    g_PhysicalDevice = ImGui_ImplVulkanH_SelectPhysicalDevice(g_Instance);\n    IM_ASSERT(g_PhysicalDevice != VK_NULL_HANDLE);",
                    """    g_PhysicalDevice = ImGui_ImplVulkanH_SelectPhysicalDevice(g_Instance);
    if (g_PhysicalDevice == VK_NULL_HANDLE)
    {
        fprintf(stderr, "[vulkan] no physical device found\\n");
        exit(50);
    }""")
        text = once(text, "    g_QueueFamily = ImGui_ImplVulkanH_SelectQueueFamilyIndex(g_PhysicalDevice);\n    IM_ASSERT(g_QueueFamily != (uint32_t)-1);",
                    """    g_QueueFamily = ImGui_ImplVulkanH_SelectQueueFamilyIndex(g_PhysicalDevice);
    if (g_QueueFamily == (uint32_t)-1)
    {
        fprintf(stderr, "[vulkan] no graphics queue family found\\n");
        exit(50);
    }""")
        text = once(text,
                    "    ImGui_ImplVulkanH_CreateOrResizeWindow(g_Instance, g_PhysicalDevice, g_Device, wd, g_QueueFamily, g_Allocator, width, height, g_MinImageCount, 0);",
                    r'''    VkImageUsageFlags image_usage = 0;
    if (g_SmokeTest)
    {
        VkSurfaceCapabilitiesKHR cap = {};
        VkResult cap_err = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_PhysicalDevice, wd->Surface, &cap);
        check_vk_result(cap_err);
        if (!(cap.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        {
            fprintf(stderr, "[vulkan] surface lacks transfer-src capability (0x%x)\n", (unsigned)cap.supportedUsageFlags);
            exit(50);
        }
        image_usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    ImGui_ImplVulkanH_CreateOrResizeWindow(g_Instance, g_PhysicalDevice, g_Device, wd, g_QueueFamily, g_Allocator, width, height, g_MinImageCount, image_usage);''')
        text = once(text,
                    "    SetupVulkanWindow(wd, surface, (int)(1280 * main_scale), (int)(800 * main_scale));",
                    r'''    RECT client = {};
    int init_w = (int)(1280 * main_scale);
    int init_h = (int)(800 * main_scale);
    if (::GetClientRect(hwnd, &client) && client.right > 0 && client.bottom > 0)
    {
        init_w = (int)client.right;
        init_h = (int)client.bottom;
    }
    SetupVulkanWindow(wd, surface, init_w, init_h);''')
        text = once(text, "ImGui_ImplWin32_Init(hwnd);",
                    "if (!ImGui_ImplWin32_Init(hwnd) && test) return 11;")
        text = once(text, "ImGui_ImplVulkan_Init(&init_info);",
                    "if (!ImGui_ImplVulkan_Init(&init_info) && test) return 11;")
        text = once(text,
                    "    ImGui_ImplVulkanH_Frame* fd = &wd->Frames[wd->FrameIndex];",
                    r'''    ImGui_ImplVulkanH_Frame* fd = &wd->Frames[wd->FrameIndex];
    const bool capture = g_SmokeTest && g_CaptureFrame;
    VkBuffer readback_buf = VK_NULL_HANDLE;
    VkDeviceMemory readback_mem = VK_NULL_HANDLE;
    VkDeviceSize readback_bytes = 0;
    bool readback_coherent = false;
    if (capture)
    {
        if (wd->Width < 100 || wd->Width > 8192 || wd->Height < 100 || wd->Height > 8192 ||
            (wd->SurfaceFormat.format != VK_FORMAT_B8G8R8A8_UNORM && wd->SurfaceFormat.format != VK_FORMAT_R8G8B8A8_UNORM))
        {
            printf("Vulkan unexpected swapchain %dx%d fmt=%d\n", wd->Width, wd->Height, (int)wd->SurfaceFormat.format);
            g_SmokeError = 51;
            return;
        }
        readback_bytes = (VkDeviceSize)(uint32_t)wd->Width * (uint32_t)wd->Height * 4;
        VkBufferCreateInfo buf_info = {};
        buf_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        buf_info.size = readback_bytes;
        buf_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        buf_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(g_Device, &buf_info, g_Allocator, &readback_buf) != VK_SUCCESS)
        {
            g_SmokeError = 52;
            return;
        }
        VkMemoryRequirements mem_req = {};
        vkGetBufferMemoryRequirements(g_Device, readback_buf, &mem_req);
        VkPhysicalDeviceMemoryProperties mem_props = {};
        vkGetPhysicalDeviceMemoryProperties(g_PhysicalDevice, &mem_props);
        uint32_t mem_type = 0xffffffffu;
        const VkMemoryPropertyFlags prefs[3] = {
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
        };
        for (int p = 0; p < 3 && mem_type == 0xffffffffu; ++p)
        {
            for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i)
            {
                if ((mem_req.memoryTypeBits & (1u << i)) &&
                    (mem_props.memoryTypes[i].propertyFlags & prefs[p]) == prefs[p])
                {
                    mem_type = i;
                    readback_coherent = (mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
                    break;
                }
            }
        }
        if (mem_type == 0xffffffffu)
        {
            vkDestroyBuffer(g_Device, readback_buf, g_Allocator);
            g_SmokeError = 52;
            return;
        }
        VkMemoryAllocateInfo alloc_info = {};
        alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc_info.allocationSize = mem_req.size;
        alloc_info.memoryTypeIndex = mem_type;
        if (vkAllocateMemory(g_Device, &alloc_info, g_Allocator, &readback_mem) != VK_SUCCESS ||
            vkBindBufferMemory(g_Device, readback_buf, readback_mem, 0) != VK_SUCCESS)
        {
            if (readback_mem != VK_NULL_HANDLE) vkFreeMemory(g_Device, readback_mem, g_Allocator);
            vkDestroyBuffer(g_Device, readback_buf, g_Allocator);
            g_SmokeError = 52;
            return;
        }
    }''')
        text = once(text, "    vkCmdEndRenderPass(fd->CommandBuffer);", r'''    vkCmdEndRenderPass(fd->CommandBuffer);
    if (capture)
    {
        VkImageMemoryBarrier to_src = {};
        to_src.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        to_src.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        to_src.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        to_src.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_src.image = fd->Backbuffer;
        to_src.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        to_src.subresourceRange.levelCount = 1;
        to_src.subresourceRange.layerCount = 1;
        vkCmdPipelineBarrier(fd->CommandBuffer, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_src);

        VkBufferImageCopy region = {};
        region.bufferOffset = 0;
        region.bufferRowLength = 0;
        region.bufferImageHeight = 0;
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageExtent.width = (uint32_t)wd->Width;
        region.imageExtent.height = (uint32_t)wd->Height;
        region.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(fd->CommandBuffer, fd->Backbuffer, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               readback_buf, 1, &region);

        VkImageMemoryBarrier to_present = {};
        to_present.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        to_present.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        to_present.dstAccessMask = 0;
        to_present.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        to_present.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_present.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_present.image = fd->Backbuffer;
        to_present.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        to_present.subresourceRange.levelCount = 1;
        to_present.subresourceRange.layerCount = 1;
        vkCmdPipelineBarrier(fd->CommandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_present);

        VkBufferMemoryBarrier to_host = {};
        to_host.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        to_host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        to_host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        to_host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_host.buffer = readback_buf;
        to_host.offset = 0;
        to_host.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(fd->CommandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &to_host, 0, nullptr);
    }''')
        text = once(text, """        err = vkQueueSubmit(g_Queue, 1, &info, fd->Fence);
        check_vk_result(err);
    }""", r'''        err = vkQueueSubmit(g_Queue, 1, &info, fd->Fence);
        check_vk_result(err);
    }
    if (capture)
    {
        if (vkWaitForFences(g_Device, 1, &fd->Fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS)
        {
            vkDestroyBuffer(g_Device, readback_buf, g_Allocator);
            vkFreeMemory(g_Device, readback_mem, g_Allocator);
            g_SmokeError = 53;
            return;
        }
        void* mapped = nullptr;
        if (vkMapMemory(g_Device, readback_mem, 0, readback_bytes, 0, &mapped) != VK_SUCCESS || !mapped)
        {
            vkDestroyBuffer(g_Device, readback_buf, g_Allocator);
            vkFreeMemory(g_Device, readback_mem, g_Allocator);
            g_SmokeError = 54;
            return;
        }
        if (!readback_coherent)
        {
            VkMappedMemoryRange range = {};
            range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
            range.memory = readback_mem;
            range.offset = 0;
            range.size = VK_WHOLE_SIZE;
            if (vkInvalidateMappedMemoryRanges(g_Device, 1, &range) != VK_SUCCESS)
            {
                vkUnmapMemory(g_Device, readback_mem);
                vkDestroyBuffer(g_Device, readback_buf, g_Allocator);
                vkFreeMemory(g_Device, readback_mem, g_Allocator);
                g_SmokeError = 54;
                return;
            }
        }
        const uint32_t w = (uint32_t)wd->Width;
        const uint32_t h = (uint32_t)wd->Height;
        const bool bgra = wd->SurfaceFormat.format == VK_FORMAT_B8G8R8A8_UNORM;
        FILE* f = fopen("frame.rgba", "wb");
        if (!f || fwrite(&w, 4, 1, f) != 1 || fwrite(&h, 4, 1, f) != 1)
        {
            if (f) fclose(f);
            vkUnmapMemory(g_Device, readback_mem);
            vkDestroyBuffer(g_Device, readback_buf, g_Allocator);
            vkFreeMemory(g_Device, readback_mem, g_Allocator);
            g_SmokeError = 55;
            return;
        }
        unsigned* row = bgra ? new unsigned[w] : nullptr;
        int write_err = 0;
        for (uint32_t y = h; y > 0; --y)
        {
            const auto* src = (const unsigned*)((const unsigned char*)mapped + (size_t)(y - 1) * w * 4);
            if (bgra)
            {
                for (uint32_t x = 0; x < w; ++x)
                    row[x] = (src[x] & 0xff00ff00u) | ((src[x] & 0xffu) << 16) | ((src[x] >> 16) & 0xffu);
                if (fwrite(row, 4, w, f) != w) { write_err = 56; break; }
            }
            else if (fwrite(src, 4, w, f) != w)
            {
                write_err = 56;
                break;
            }
        }
        delete[] row;
        vkUnmapMemory(g_Device, readback_mem);
        vkDestroyBuffer(g_Device, readback_buf, g_Allocator);
        vkFreeMemory(g_Device, readback_mem, g_Allocator);
        if (fclose(f) && !write_err) write_err = 57;
        if (write_err)
        {
            g_SmokeError = write_err;
            return;
        }
        g_CaptureDone = true;
    }''')
        text = once(text,
                    "                ImGui_ImplVulkanH_CreateOrResizeWindow(g_Instance, g_PhysicalDevice, g_Device, &g_MainWindowData, g_QueueFamily, g_Allocator, fb_width, fb_height, g_MinImageCount, 0);",
                    "                ImGui_ImplVulkanH_CreateOrResizeWindow(g_Instance, g_PhysicalDevice, g_Device, &g_MainWindowData, g_QueueFamily, g_Allocator, fb_width, fb_height, g_MinImageCount, g_SmokeTest ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);")
        text = once(text, """            FrameRender(wd, draw_data);
            FramePresent(wd);""", r'''            if (test && g_SwapChainRebuild)
            {
                static int rebuilds = 0;
                if (++rebuilds > 4) return 58;
                RECT rc = {};
                if (!::GetClientRect(hwnd, &rc) || rc.right <= 0 || rc.bottom <= 0) return 58;
                ImGui_ImplVulkan_SetMinImageCount(g_MinImageCount);
                ImGui_ImplVulkanH_CreateOrResizeWindow(g_Instance, g_PhysicalDevice, g_Device, wd, g_QueueFamily,
                                                       g_Allocator, (int)rc.right, (int)rc.bottom, g_MinImageCount,
                                                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
                wd->FrameIndex = 0;
                g_SwapChainRebuild = false;
            }
            g_CaptureFrame = (test && frames == 3);
            g_CaptureDone = false;
            FrameRender(wd, draw_data);
            if (test && g_SmokeError) return g_SmokeError;
            FramePresent(wd);
            if (test && g_SwapChainRebuild) continue;
            if (test && frames == 3 && !g_CaptureDone) return 59;''')
        text = once(text, """        if (!is_minimized)
        {""", """        if (test && is_minimized) return 19;
        if (!is_minimized)
        {""")
        anchor = "if (test && frames == 3 && !g_CaptureDone) return 59;"
    elif backend.startswith("dx9"):
        text = once(text, "ImGui_ImplWin32_Init(hwnd);",
                    "if (!ImGui_ImplWin32_Init(hwnd) && test) return 11;")
        text = once(text, "ImGui_ImplDX9_Init(g_pd3dDevice);",
                    "if (!ImGui_ImplDX9_Init(g_pd3dDevice) && test) return 11;")
        if backend == "dx9on12":
            # LLVM-MinGW does not include d3d9on12.h. This is the Windows SDK's
            # D3D9ON12_ARGS layout with a system-managed device and queues.
            text = once(text, """    if ((g_pD3D = Direct3DCreate9(D3D_SDK_VERSION)) == nullptr)
        return false;""", r'''    RECT client = {};
    if (!::GetClientRect(hWnd, &client) || client.right <= 0 || client.bottom <= 0)
    {
        if (g_SmokeTest) printf("D3D9On12 GetClientRect failed hwnd=%p rect=%ldx%ld err=%lu\n",
                                (void*)hWnd, (long)client.right, (long)client.bottom, (unsigned long)::GetLastError());
        return false;
    }
    struct Override { BOOL enable; IUnknown* device; IUnknown* queues[2]; UINT count; UINT mask; };
    Override options = {};
    options.enable = TRUE;
    using Create = IDirect3D9* (WINAPI*)(UINT, Override*, UINT);
    HMODULE d3d9_dll = ::LoadLibraryW(L"d3d9.dll");
    auto create = d3d9_dll ? reinterpret_cast<Create>(::GetProcAddress(d3d9_dll, "Direct3DCreate9On12")) : nullptr;
    if (!create || !(g_pD3D = create(D3D_SDK_VERSION, &options, 1)))
    {
        if (g_SmokeTest) printf("D3D9On12 Direct3DCreate9On12 failed dll=%p fn=%p err=%lu\n",
                                (void*)d3d9_dll, (void*)create, (unsigned long)::GetLastError());
        return false;
    }''')
        else:
            text = once(text, """    if ((g_pD3D = Direct3DCreate9(D3D_SDK_VERSION)) == nullptr)
        return false;""", r'''    RECT client = {};
    if (!::GetClientRect(hWnd, &client) || client.right <= 0 || client.bottom <= 0)
    {
        if (g_SmokeTest) printf("D3D9 GetClientRect failed hwnd=%p rect=%ldx%ld err=%lu\n",
                                (void*)hWnd, (long)client.right, (long)client.bottom, (unsigned long)::GetLastError());
        return false;
    }
    if ((g_pD3D = Direct3DCreate9(D3D_SDK_VERSION)) == nullptr)
    {
        if (g_SmokeTest) printf("D3D9 Direct3DCreate9 failed err=%lu\n", (unsigned long)::GetLastError());
        return false;
    }''')
        text = once(text, "    g_d3dpp.Windowed = TRUE;", """    g_d3dpp.BackBufferWidth = (UINT)client.right;
    g_d3dpp.BackBufferHeight = (UINT)client.bottom;
    g_d3dpp.hDeviceWindow = hWnd;
    g_d3dpp.Windowed = TRUE;""")
        text = once(text, """    if (g_pD3D->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hWnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &g_d3dpp, &g_pd3dDevice) < 0)
        return false;""", r'''    HRESULT creation = g_pD3D->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hWnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &g_d3dpp, &g_pd3dDevice);
    if (FAILED(creation))
    {
        UINT adapters = g_pD3D->GetAdapterCount();
        printf("D3D9 CreateDevice failed %08lx hwnd=%p client=%ldx%ld remote=%d adapters=%u\n",
               (unsigned long)creation, (void*)hWnd, (long)client.right, (long)client.bottom,
               ::GetSystemMetrics(SM_REMOTESESSION), (unsigned)adapters);
        for (UINT a = 0; a < adapters; ++a)
        {
            D3DADAPTER_IDENTIFIER9 ident = {};
            D3DDISPLAYMODE mode = {};
            D3DCAPS9 caps = {};
            HRESULT id_hr = g_pD3D->GetAdapterIdentifier(a, 0, &ident);
            HRESULT mode_hr = g_pD3D->GetAdapterDisplayMode(a, &mode);
            HRESULT caps_hr = g_pD3D->GetDeviceCaps(a, D3DDEVTYPE_HAL, &caps);
            HRESULT dev_hr = SUCCEEDED(mode_hr)
                ? g_pD3D->CheckDeviceType(a, D3DDEVTYPE_HAL, mode.Format, mode.Format, TRUE)
                : mode_hr;
            HRESULT ds_hr = SUCCEEDED(mode_hr)
                ? g_pD3D->CheckDepthStencilMatch(a, D3DDEVTYPE_HAL, mode.Format, mode.Format, D3DFMT_D16)
                : mode_hr;
            printf("D3D9 adapter%u id_hr=%08lx desc=\"%s\" mode_hr=%08lx %ux%u fmt=%u caps_hr=%08lx devcaps=%08lx dev_hr=%08lx ds_hr=%08lx\n",
                   (unsigned)a, (unsigned long)id_hr, SUCCEEDED(id_hr) ? ident.Description : "?",
                   (unsigned long)mode_hr, (unsigned)mode.Width, (unsigned)mode.Height, (unsigned)mode.Format,
                   (unsigned long)caps_hr, (unsigned long)caps.DevCaps,
                   (unsigned long)dev_hr, (unsigned long)ds_hr);
        }
        return false;
    }''')
        text = once(text, """        if (g_DeviceLost)
        {
            HRESULT hr = g_pd3dDevice->TestCooperativeLevel();""", r'''        if (g_DeviceLost)
        {
            HRESULT hr = g_pd3dDevice->TestCooperativeLevel();
            if (test)
            {
                printf("D3D9 device lost coop=%08lx\n", (unsigned long)hr);
                return 28;
            }''')
        text = once(text, """            ResetDevice();
        }""", """            ResetDevice();
            if (test && g_SmokeError) return g_SmokeError;
        }""")
        text = once(text, """    HRESULT hr = g_pd3dDevice->Reset(&g_d3dpp);
    if (hr == D3DERR_INVALIDCALL)
        IM_ASSERT(0);""", r'''    HRESULT hr = g_pd3dDevice->Reset(&g_d3dpp);
    if (FAILED(hr))
    {
        if (g_SmokeTest)
        {
            printf("D3D9 Reset failed %08lx\n", (unsigned long)hr);
            g_SmokeError = 29;
            return;
        }
        if (hr == D3DERR_INVALIDCALL)
            IM_ASSERT(0);
    }''')
        text = once(text,
                    """        g_pd3dDevice->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, clear_col_dx, 1.0f, 0);
        if (g_pd3dDevice->BeginScene() >= 0)
        {
            ImGui::Render();
            ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());
            g_pd3dDevice->EndScene();
        }""",
                    r'''        HRESULT clear_hr = g_pd3dDevice->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, clear_col_dx, 1.0f, 0);
        if (test && FAILED(clear_hr)) { printf("D3D9 Clear failed %08lx\n", (unsigned long)clear_hr); return 25; }
        HRESULT begin_hr = g_pd3dDevice->BeginScene();
        if (begin_hr >= 0)
        {
            ImGui::Render();
            ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());
            HRESULT end_hr = g_pd3dDevice->EndScene();
            if (test && FAILED(end_hr)) { printf("D3D9 EndScene failed %08lx\n", (unsigned long)end_hr); return 27; }
        }
        else if (test)
        {
            printf("D3D9 BeginScene failed %08lx\n", (unsigned long)begin_hr);
            return 26;
        }''')
        anchor = "HRESULT result = g_pd3dDevice->Present(nullptr, nullptr, nullptr, nullptr);"
        text = once(text, anchor, dx_readback(backend) + anchor + "\n        if (test && FAILED(result)) { printf(\"D3D9 Present failed %08lx\\n\", (unsigned long)result); return 16; }")
        anchor = "if (test && FAILED(result)) { printf(\"D3D9 Present failed %08lx\\n\", (unsigned long)result); return 16; }"
    else:
        text = once(text, "ImGui_ImplWin32_Init(hwnd);",
                    "if (!ImGui_ImplWin32_Init(hwnd) && test) return 11;")
        if backend in ("dx10", "dx11"):
            init_call = "ImGui_ImplDX10_Init(g_pd3dDevice);" if backend == "dx10" else "ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);"
            text = once(text, init_call, f"if (!{init_call[:-1]} && test) return 11;")
            text = once(text, "g_pSwapChain->ResizeBuffers(0, g_ResizeWidth, g_ResizeHeight, DXGI_FORMAT_UNKNOWN, 0);",
                        "HRESULT resize_hr = g_pSwapChain->ResizeBuffers(0, g_ResizeWidth, g_ResizeHeight, DXGI_FORMAT_UNKNOWN, 0);\n            if (test && FAILED(resize_hr)) return 29;")
            draw = f"ImGui_Impl{backend.upper()}_RenderDrawData(ImGui::GetDrawData());"
            text = once(text, draw, draw + dx_readback(backend))
        elif backend == "dx12":
            text = once(text, "ImGui_ImplDX12_Init(&init_info);",
                        "if (!ImGui_ImplDX12_Init(&init_info) && test) return 11;")
            text = once(text, """        if ((g_SwapChainOccluded && g_pSwapChain->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED) || ::IsIconic(hwnd))
        {
            ::Sleep(10);
            continue;
        }""", """        if (test && ::IsIconic(hwnd)) return 19;
        if (test && g_SmokeError) return g_SmokeError;
        if ((g_SwapChainOccluded && g_pSwapChain->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED) || ::IsIconic(hwnd))
        {
            ::Sleep(10);
            continue;
        }""")
            text = once(text, """        if (g_DeviceLost)
        {
            ::Sleep(10);
            continue;
        }""", """        if (g_DeviceLost)
        {
            if (test) return 40;
            ::Sleep(10);
            continue;
        }""")
            text = once(text, """        if (frameCtx == nullptr)
        {
            g_DeviceLost = true;
            continue;
        }""", """        if (frameCtx == nullptr)
        {
            if (test) return 40;
            g_DeviceLost = true;
            continue;
        }""")
            text = once(text, "        frameCtx->CommandAllocator->Reset();",
                        "        HRESULT alloc_hr = frameCtx->CommandAllocator->Reset();\n        if (test && FAILED(alloc_hr)) return 43;")
            text = once(text, "        g_pd3dCommandList->Reset(frameCtx->CommandAllocator, nullptr);",
                        "        HRESULT list_hr = g_pd3dCommandList->Reset(frameCtx->CommandAllocator, nullptr);\n        if (test && FAILED(list_hr)) return 43;")
            text = once(text, """        ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), g_pd3dCommandList);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
        g_pd3dCommandList->ResourceBarrier(1, &barrier);
        g_pd3dCommandList->Close();

        g_pd3dCommandQueue->ExecuteCommandLists(1, (ID3D12CommandList* const*)&g_pd3dCommandList);
        g_pd3dCommandQueue->Signal(g_fence, ++g_fenceLastSignaledValue);
        frameCtx->FenceValue = g_fenceLastSignaledValue;""", "        " + dx12_readback_block())
            text = once(text, 'IM_ASSERT(SUCCEEDED(result) && "Failed to resize swapchain.");',
                        'if (g_SmokeTest && FAILED(result)) { printf("D3D12 ResizeBuffers failed %08lx\\n", (unsigned long)result); g_SmokeError = 49; }\n            IM_ASSERT(SUCCEEDED(result) && "Failed to resize swapchain.");')
        anchor = "g_SwapChainOccluded = (hr == DXGI_STATUS_OCCLUDED);"
        text = once(text, anchor, anchor + """
        if (test && FAILED(hr)) { printf("DXGI Present failed %08lx\\n", (unsigned long)hr); return 17; }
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
