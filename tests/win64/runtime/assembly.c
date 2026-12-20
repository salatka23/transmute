#include "api.h"

#ifdef PRIVATE_EXPORTS
// A relocated pointer makes a second, dynamically loaded copy meaningful.
static u32 cookie=0x5ca1ab1e;
EXPORT u32* volatile origin=&cookie;
EXPORT u32 private_value(u32 x) { return x ^ *origin; }
#else
IMPORT u32 private_value(u32);
IMPORT u32 GetModuleFileNameW(handle,u16*,u32);

int entry(void) {
    if (private_value(0x12345678)!=0x4e95fd66) return 1;
    handle imported=GetModuleHandleW(W("ORBIT.DLL"));
    u16 path[256];
    u32 count=GetModuleFileNameW(imported,path,256);
    static const u16 expected[]=u"\\mix.art\\orbit.dll";
    const u32 n=sizeof(expected)/2-1;
    if (!imported || count<n || count>=256 || path[count]) return 2;
    for (u32 i=0;i<n;++i) {
        u16 ch=path[count-n+i];
        if (ch>='A' && ch<='Z') ch+=32;
        if (ch!=expected[i]) return 3;
    }
    // A sibling on disk is invisible unless it has a manifest entry.
    if (LoadLibraryW(W("spare.dll"))) return 4;
    handle dynamic=LoadLibraryW(W("SECOND"));
    if (!dynamic || dynamic==imported) return 5;
    u32 (*fn)(u32)=(u32(*)(u32))GetProcAddress(dynamic,"private_value");
    if (!fn || fn(0x5ca1ab1e) || !FreeLibrary(dynamic)) return 6;
    return PRINT("private assembly imports verified\n") ? 0 : 7;
}
#endif
