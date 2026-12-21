// Reports which d3d11.dll answered and the guest path it was loaded under.
#include "api.h"

IMPORT u32 D3D11CreateDevice(void*, u32, void*, u32, const u32*, u32, u32, void**, u32*, void**);
IMPORT u32 GetModuleFileNameW(handle, u16*, u32);

int entry(void) {
    u32 level = 0;
    void* device = (void*)1;
    const u32 result = D3D11CreateDevice(0, 99, 0, 0, 0, 0, 7, &device, &level, 0);
    u16 path[64];
    const u32 length = GetModuleFileNameW(GetModuleHandleW(W("d3d11.dll")), path, 64);
    static const char system32[] = "C:\\Windows\\System32\\d3d11.dll";
    int system_path = length == sizeof system32 - 1;
    for (u32 i = 0; system_path && i < length; ++i) system_path = path[i] == (u16)system32[i];
    if (!system_path) return 2;
    if (result == 0x5a5a0d3du && level == 0xd3d && !device) return PRINT("stand-in d3d11.dll\n") ? 0 : 3;
    return PRINT("built-in d3d11.dll\n") ? 0 : 4;
}
