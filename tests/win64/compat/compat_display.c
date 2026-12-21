// A guest has no WDDM kernel-mode display driver and no enumerable display
// device interfaces; the public entry points report that the documented way
// (Microsoft Learn) so Direct3D runtimes such as DXVK fall back cleanly.
#include "api.h"

IMPORT long D3DKMTOpenAdapterFromLuid(void*);
IMPORT long D3DKMTCloseAdapter(const void*);
IMPORT long GetDisplayConfigBufferSizes(u32, u32*, u32*);
IMPORT long QueryDisplayConfig(u32, u32*, void*, u32*, void*, void*);
IMPORT handle SetupDiGetClassDevsW(const void*, const u16*, handle, u32);
IMPORT int SetupDiEnumDeviceInterfaces(handle, void*, const void*, u32, void*);
IMPORT int SetupDiGetDeviceInterfaceDetailW(handle, void*, void*, u32, u32*, void*);
IMPORT handle SetupDiOpenDevRegKey(handle, void*, u32, u32, u32, u32);
IMPORT int SetupDiDestroyDeviceInfoList(handle);
IMPORT int ProcessIdToSessionId(u32, u32*);
IMPORT u32 GetCurrentProcessId(void);
IMPORT int AllocateLocallyUniqueId(u64*);

int entry(void) {
    u32 open[5] = {0};
    if ((u32)D3DKMTOpenAdapterFromLuid(open) != 0xc00000bbu || open[2]) return 1;
    if ((u32)D3DKMTCloseAdapter(open) != 0xc00000bbu) return 2;
    u32 paths = 7, modes = 7;
    if (GetDisplayConfigBufferSizes(2, &paths, &modes) != 50) return 3;
    if (QueryDisplayConfig(2, &paths, 0, &modes, 0, 0) != 50) return 4;
    static const u32 display_class[4] = {0x1ca05180, 0x4ac2a5b4, 0x3cd8e7a5, 0x9ebfb6ef};
    handle set = SetupDiGetClassDevsW(display_class, 0, 0, 0x12); // DIGCF_PRESENT | DEVICEINTERFACE
    if (!set || set == (handle)-1) return 5;
    u32 data[8] = {32};
    SetLastError(0);
    if (SetupDiEnumDeviceInterfaces(set, 0, display_class, 0, data) || GetLastError() != 259) return 6;
    u32 needed = 0;
    if (SetupDiGetDeviceInterfaceDetailW(set, data, 0, 0, &needed, 0)) return 7;
    if (SetupDiOpenDevRegKey(set, data, 1, 0, 1, 0x20019) != (handle)-1) return 8;
    if (!SetupDiDestroyDeviceInfoList(set) || SetupDiDestroyDeviceInfoList(set) || GetLastError() != 6) return 9;
    u32 session = 99;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || session != 1) return 10;
    u64 first = 0, second = 0;
    if (!AllocateLocallyUniqueId(&first) || !AllocateLocallyUniqueId(&second) || !first || first == second) return 11;
    return PRINT("no display driver: D3DKMT, display config and SetupAPI report absence\n") ? 0 : 12;
}
