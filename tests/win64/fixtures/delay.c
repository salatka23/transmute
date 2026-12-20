#include "api.h"

// Guest-side delay-load policy. Each helper receives the descriptor and
// address of the exact slot used by lld's AMD64 delay thunk.
struct descriptor {
    u32 attrs, name, handle_rva, iat, names, bound, unload, timestamp;
};
extern const u8 __ImageBase;
IMPORT u32 observe(u32*);
IMPORT u32 optional_feature(u32);
static volatile u32 resolutions, errors;
static u32 local_default(u32 value) { return value+7; }

void* __delayLoadHelper2(const struct descriptor* desc, void** slot) {
    ++resolutions;
    const u8 *image=&__ImageBase;
    const char* name=(const char*)(image+desc->name);
    handle* module=(handle*)(image+desc->handle_rva);
    void** first=(void**)(image+desc->iat);
    u64 index=(u64)(slot-first);
    if (desc->attrs!=1 || index || *module) ++errors;
    const u64 rva=((const u64*)(image+desc->names))[index];
    const char* symbol=(const char*)image+rva+2;
    u16 path[64];
    unsigned n=0;
    for (; n<63 && name[n]; ++n) path[n]=(u8)name[n];
    path[n]=0;
    *module=LoadLibraryW(path);
    void* target;
    if (*module) target=GetProcAddress(*module,symbol);
    else {
        if (GetLastError()!=126 || *symbol!='o') ++errors;
        target=local_default;
    }
    *slot=target;
    return target;
}

u32 entry(void) {
    if (resolutions || GetModuleHandleW(W("late64.dll"))) return 1;
    // The guest handles absence of the optional DLL itself.
    if (optional_feature(8)!=15 || optional_feature(12)!=19 || resolutions!=1) return 2;
    u32 value=0;
    if (observe(&value)!=0x1234 || value!=0x1234 || observe(&value)!=0x1234) return 3;
    if (errors || resolutions!=2) return 4;
    handle dll=GetModuleHandleW(W("late64.dll"));
    if (!dll || !FreeLibrary(dll) || value!=0x5678) return 5;
    return PRINT("guest delay load and missing optional DLL OK\n") ? 0 : 6;
}
