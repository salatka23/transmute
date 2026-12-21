// Owned stand-in for a third-party Direct3D DLL: `--d3d dxvk=DIR` must load
// this PE under the System32 name instead of the built-in module.
#include "api.h"

EXPORT u32 D3D11CreateDevice(void* adapter, u32 type, void* software, u32 flags, const u32* levels, u32 count,
                             u32 sdk, void** device, u32* level, void** context) {
    (void)adapter; (void)type; (void)software; (void)flags; (void)levels; (void)count; (void)sdk;
    if (device) *device = 0;
    if (level) *level = 0xd3d;
    if (context) *context = 0;
    return 0x5a5a0d3du;
}
