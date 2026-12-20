#include "api.h"

// Deliberately import a valid name from the wrong DLL. This entry must
// never resolve to the unrelated service of the same name in kernel32.
IMPORT u32 GetTickCount(void);
static int absent(handle dll,const char* name) {
    SetLastError(0);
    return !GetProcAddress(dll,name) && GetLastError()==127;
}
typedef struct { const u16* dll; const char* symbol; } library;
static const library cases[]={
    {W("kErNeL32.DLL"),"VirtualAlloc"},
    {W("USER32"),"DispatchMessageW"},
    {W("gdi32.dll"),"CreateSolidBrush"},
    {W("advapi32"),"RegCreateKeyExW"},
    {W("ole32"),"CoCreateGuid"},
    {W("oleaut32"),"VariantClear"},
    {W("comctl32"),"SetWindowSubclass"},
    {W("shlwapi"),"PathIsRelativeW"},
    {W("shell32"),"CommandLineToArgvW"},
    {W("version"),"VerQueryValueW"},
    {W("ntdll"),"NtQueryInformationProcess"},
    {W("msvcrt"),"malloc"},
    {W("imm32"),"ImmReleaseContext"},
    {W("WS2_32"),"WSAStartup"},
    {W("bcrypt"),"BCryptGenRandom"},
    {W("d3d11"),"D3D11CreateDevice"}
};
enum { count=sizeof(cases)/sizeof(*cases) };
static handle handles[count];

u32 entry(u32 exercise_wrong_import) {
    if (exercise_wrong_import) { GetTickCount(); return 91; }
    handle kernel=GetModuleHandleW(W("kernel32"));
    handle user=GetModuleHandleW(W("user32"));
    if (!kernel || !user || !absent(user,"GetTickCount") || !absent(user,"VirtualAlloc")) return 1;
    if (!absent(kernel,"virtualalloc") || !absent(kernel,"GetTickCountW") ||
        !absent(kernel,(const char*)65535) || !absent((handle)1,"GetLastError")) return 2;
    for (unsigned i=0;i<count;++i) {
        handles[i]=LoadLibraryW(cases[i].dll);
        if (!handles[i] || !GetProcAddress(handles[i],cases[i].symbol)) return 10+i;
    }
    for (unsigned i=0;i<count;++i)
        for (unsigned j=0;j<count;++j)
            if (i!=j && !absent(handles[i],cases[j].symbol)) return 40+i;
    if (GetProcAddress(handles[5],(const char*)9)!=GetProcAddress(handles[5],"VariantClear") ||
        GetProcAddress(handles[6],(const char*)410)!=GetProcAddress(handles[6],"SetWindowSubclass") ||
        !absent(user,(const char*)410)) return 60;
    if (LoadLibraryW(W("api-ms-win-core-memory-l1-1-0.dll"))!=kernel ||
        !GetProcAddress(LoadLibraryW(W("kernelbase.dll")),"VirtualAlloc")) return 61;
    typedef u64 (*Length)(const char*);
    Length length=(Length)GetProcAddress(LoadLibraryW(W("api-ms-win-crt-string-l1-1-0.dll")),"strlen");
    if (!length || length("export")!=6 || !absent(user,"_iob")) return 62;
    if (!GetProcAddress(handles[11],"_iob") || !GetProcAddress(handles[10],"RtlVirtualUnwind") ||
        !GetProcAddress(kernel,"RtlVirtualUnwind")) return 63;
    typedef u8* (*AllocateBytes)(const char*,u32);
    typedef u32 (*ByteLength)(u8*);
    typedef void (*Release)(u8*);
    AllocateBytes bytes=(AllocateBytes)GetProcAddress(handles[5],(const char*)150);
    ByteLength size=(ByteLength)GetProcAddress(handles[5],"SysStringByteLen");
    Release release=(Release)GetProcAddress(handles[5],(const char*)6);
    if (!bytes || bytes!=(AllocateBytes)GetProcAddress(handles[5],"SysAllocStringByteLen") ||
        !size || size!=(ByteLength)GetProcAddress(handles[5],(const char*)149) || !release) return 65;
    u8 *binary=bytes("a\0b\x81\xff",5);
    if (!binary || size(binary)!=5 || binary[0]!='a' || binary[1] || binary[2]!='b' ||
        binary[3]!=129 || binary[4]!=255 || binary[5] || binary[6]) return 66;
    release(binary);
    return PRINT("system module exports and ordinals OK\n") ? 0 : 64;
}
