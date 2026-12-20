// Check installation through Win32 in a fresh process, without depending
// on how the runtime serializes its prefix-private registry.
#include "api.h"

IMPORT long RegOpenKeyExW(handle,const u16*,u32,u32,handle*);
IMPORT long RegQueryValueExW(handle,const u16*,u32*,u32*,void*,u32*);
IMPORT long RegCloseKey(handle);

static int matches(handle key, const u16* name, const u16* expected) {
    u16 value[128];
    u32 type=0, size=sizeof(value);
    if (RegQueryValueExW(key,name,0,&type,value,&size) || type!=1 || !size ||
        (size&1) || size>sizeof(value) || value[size/2-1]) return 0;
    for (unsigned i=0;i<size/2;++i)
        if (value[i]!=expected[i] || (!value[i] && i+1!=size/2)) return 0;
    return 1;
}

u32 entry(u32 installed) {
    const handle machine=(handle)(u64)0xffffffff80000002ull;
    handle k=0;
    long status=RegOpenKeyExW(machine,
        W("Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\7-Zip"),0,0x20019,&k);
    if (installed) {
        if (status || !matches(k,W("DisplayName"),W("7-Zip 26.06 (x64)")) ||
            !matches(k,W("InstallLocation"),W("C:\\Apps\\7-Zip\\")) ||
            !matches(k,W("QuietUninstallString"),W("\"C:\\Apps\\7-Zip\\Uninstall.exe\" /S"))) return 1;
        if (RegCloseKey(k)) return 2;
    } else if (status!=2) return 3;
    status=RegOpenKeyExW(machine,W("Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\7zFM.exe"),
                         0,0x20019,&k);
    if (installed) {
        if (status || !matches(k,0,W("C:\\Apps\\7-Zip\\7zFM.exe")) || RegCloseKey(k)) return 4;
        return PRINT("registered\n") ? 0 : 5;
    }
    return status==2 && PRINT("absent\n") ? 0 : 6;
}
