// A plug-in in a directory of its own, whose helper is beside it. The program
// has a library with the helper's name too, and the flags of the call choose.
#include "api.h"

#if defined(HELPER)
EXPORT u32 where(void) { return HELPER; }
int DllMain(handle m,u32 reason,handle reserved) { return 1; }
#elif defined(PLUGIN)
IMPORT u32 where(void);
EXPORT u32 found(void) { return where(); }
int DllMain(handle m,u32 reason,handle reserved) { return 1; }
#else
IMPORT handle LoadLibraryExW(const u16*,handle,u32);

enum { ALTERED=8, LOAD_DIR=0x100, DEFAULT_DIRS=0x1000 };
enum { NONE=0, PROGRAM=1, PLUGINS=2 };

static u32 from(const u16* path,u32 flags) {
    handle m=LoadLibraryExW(path,0,flags);
    if (!m) return NONE;
    u32 (*found)(void)=(u32(*)(void))GetProcAddress(m,"found");
    const u32 result=found ? found() : 99;
    FreeLibrary(m);
    return result;
}

void entry(void) {
    u32 bad=0;
    // The program's directory comes first, however the plug-in was named.
    if (from(L"C:\\app\\plug\\plugin.dll",0)!=PROGRAM) bad|=1;
    if (from(L"C:\\app\\plug\\plugin.dll",ALTERED)!=PLUGINS) bad|=2;
    if (from(L"C:\\app\\plug\\plugin.dll",LOAD_DIR|DEFAULT_DIRS)!=PLUGINS) bad|=4;
    // The flags count for one call only.
    if (from(L"C:\\app\\plug\\plugin.dll",0)!=PROGRAM) bad|=8;
    // The helper of this one is nowhere but beside it, two imports away.
    if (from(L"C:\\app\\plug\\deep.dll",0)!=NONE) bad|=16;
    if (GetLastError()!=126) bad|=32;
    if (from(L"C:\\app\\plug\\deep.dll",ALTERED)!=PLUGINS) bad|=64;
    // And this one's is in the program's directory only, which an altered
    // search leaves out.
    if (from(L"C:\\app\\plug\\outer.dll",ALTERED)!=NONE) bad|=128;
    if (from(L"C:\\app\\plug\\outer.dll",LOAD_DIR|DEFAULT_DIRS)!=PROGRAM) bad|=256;
    ExitProcess(bad);
}
#endif
