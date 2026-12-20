#include "api.h"

IMPORT long RegCreateKeyExW(handle,const u16*,u32,u16*,u32,u32,void*,handle*,u32*);
IMPORT long RegSetValueExW(handle,const u16*,u32,u32,const void*,u32);
IMPORT long RegCloseKey(handle);
typedef u32 (*Query)(u32,u32,const u16*,const u16*,u16*,u32*);

static int put(handle root,const u16* subkey,const u16* name,const u16* value) {
    handle key;
    u32 count=1;
    while (value[count-1]) ++count;
    if (RegCreateKeyExW(root,subkey,0,0,0,2,0,&key,0)) return 0;
    return !RegSetValueExW(key,name,0,1,value,count*2) && !RegCloseKey(key);
}
static int same(const u16* a,const u16* b) {
    while (*a && *a==*b) { ++a; ++b; }
    return *a==*b;
}
#define HKCU ((handle)0xffffffff80000001ULL)
#define HKCR ((handle)0xffffffff80000000ULL)
#define ASSOC W(".TmT")
static const u16 command[]=L"\"C:\\Tools π\\editor.exe\" --open \"%1\"";
static u16 output[260];

u32 entry(void) {
    handle shell=LoadLibraryW(W("shlwapi"));
    Query query=(Query)GetProcAddress(shell,"AssocQueryStringW");
    if (!query) return 1;
    u32 n=260;
    if (query(0x440,1,ASSOC,0,output,&n)!=0x80070483u) return 2;
    if (!put(HKCR,ASSOC,0,W("TmT.File")) ||
        !put(HKCR,ASSOC,W("Content Type"),W("text/plain")) ||
        !put(HKCR,W("TmT.File"),0,W("Example document")) ||
        !put(HKCR,W("TmT.File\\shell\\open\\command"),0,command) ||
        !put(HKCR,W("TmT.File\\shell\\edit\\command"),0,W("edit.exe %1"))) return 3;
    n=0;
    if (query(0,1,ASSOC,0,0,&n)!=1 || n!=sizeof(command)/2) return 4;
    output[2]=0x1234; n=2;
    if (query(32,1,ASSOC,0,output,&n)!=0x80004003u || n!=sizeof(command)/2 || output[2]!=0x1234)
        return 5;
    n=260;
    if (query(0,1,W(".tmt"),0,output,&n) || !same(output,command) || n!=sizeof(command)/2) return 6;
    n=260;
    if (query(0,2,ASSOC,0,output,&n) || !same(output,W("C:\\Tools π\\editor.exe"))) return 7;
    n=260;
    if (query(0,1,W("tmt.file"),W("edit"),output,&n) || !same(output,W("edit.exe %1"))) return 8;
    n=260;
    if (query(0,14,ASSOC,0,output,&n) || !same(output,W("text/plain"))) return 9;
    n=260;
    if (query(0,3,ASSOC,0,output,&n) || !same(output,W("Example document"))) return 10;
    if (!put(HKCU,W("Software\\Classes\\.tmt"),0,W("User.File"))) return 11;
    n=260;
    if (query(0,20,ASSOC,0,output,&n) || !same(output,W("User.File"))) return 12;
    n=260;
    if (query(16,20,ASSOC,0,output,&n) || !same(output,W("TmT.File"))) return 13;
    n=260;
    if (query(0x440,1,ASSOC,0,output,&n)!=0x80070483u) return 14;
    if (query(0,1,ASSOC,0,0,0)!=0x80070057u) return 15;
    return PRINT("private shell associations OK\n") ? 0 : 16;
}
