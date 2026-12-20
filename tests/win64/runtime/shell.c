#include "api.h"

IMPORT int PathRemoveFileSpecW(u16*);
IMPORT u16* PathCombineW(u16*,const u16*,const u16*);
IMPORT int PathAppendW(u16*,const u16*);
IMPORT int PathIsRelativeW(const u16*);
IMPORT int PathCanonicalizeW(u16*,const u16*);
IMPORT u16* PathFindExtensionW(const u16*);
IMPORT u16* PathFindFileNameW(const u16*);
IMPORT void PathRemoveExtensionW(u16*);
IMPORT int PathGetDriveNumberW(const u16*);
IMPORT void PathStripPathW(u16*);
IMPORT int PathIsNetworkPathW(const u16*);
IMPORT u32 SHGetFolderPathW(handle,int,handle,u32,u16*);
IMPORT u32 SHGetSpecialFolderLocation(handle,int,void**);
IMPORT int SHGetSpecialFolderPathW(handle,u16*,int,int);
IMPORT int SHGetPathFromIDListW(const void*,u16*);
IMPORT void CoTaskMemFree(void*);
IMPORT u16** CommandLineToArgvW(const u16*,int*);
IMPORT handle LocalFree(handle);
IMPORT int GetModuleHandleExW(u32,const u16*,handle*);
IMPORT void* RtlPcToFileHeader(const void*,handle*);

static int same(const u16* p,const u16* q) {
    while (*p && *p==*q) { ++p; ++q; }
    return *p==*q;
}
static u16 path[260]=L"C:\\example.exe";
IMPORT void ColorRGBToHLS(u32,u16*,u16*,u16*);
IMPORT u32 ColorHLSToRGB(u16,u16,u16);
IMPORT u32 ColorAdjustLuma(u32,int,int);
int entry(void) {
    u16 h,l,s;
    ColorRGBToHLS(0xff00,&h,&l,&s);
    if (h!=80 || l!=120 || s!=240 || ColorHLSToRGB(h,l,s)!=0xff00 ||
        ColorHLSToRGB(0,120,240)!=255 || ColorHLSToRGB(160,120,240)!=0xff0000) return 14;
    if (ColorAdjustLuma(0x123456,1000,1)!=0xffffff || ColorAdjustLuma(0x123456,-1000,1)) return 15;
    if (!PathRemoveFileSpecW(path) || !same(path,W("C:\\")) || PathRemoveFileSpecW(path)) return 1;
    if (!PathAppendW(path,W("資料\\one")) || !same(path,W("C:\\資料\\one"))) return 2;
    if (PathCombineW(path,path,W("..\\first.ini"))!=path || !same(path,W("C:\\資料\\first.ini"))) return 3;
    if (PathFindExtensionW(path)!=path+11 || PathFindFileNameW(path)!=path+6) return 4;
    if (PathIsRelativeW(path) || !PathIsRelativeW(W("file")) || PathGetDriveNumberW(path)!=2) return 5;
    PathRemoveExtensionW(path);
    PathStripPathW(path);
    if (!same(path,W("first")) || !PathIsNetworkPathW(W("\\\\server\\share"))) return 6;
    if (!PathCanonicalizeW(path,W("C:\\x\\y\\..\\.\\two")) || !same(path,W("C:\\x\\two"))) return 7;
    if (SHGetFolderPathW(0,0x801a,0,0,path) || !same(path,W("C:\\Users\\Transmute\\AppData\\Roaming"))) return 8;
    void *list=0;
    if (SHGetSpecialFolderLocation(0,0x11,&list) || !list || SHGetPathFromIDListW(list,path)) return 16;
    CoTaskMemFree(list);
    if (!SHGetSpecialFolderPathW(0,path,5,1) || !same(path,W("C:\\Users\\Transmute\\Documents"))) return 17;
    if (SHGetSpecialFolderLocation(0,5,&list) || !list || !SHGetPathFromIDListW(list,path) ||
        !same(path,W("C:\\Users\\Transmute\\Documents"))) return 18;
    CoTaskMemFree(list);
    list=(void*)1;
    if (SHGetSpecialFolderLocation(0,0xff,&list)!=0x80070057u || list ||
        SHGetSpecialFolderLocation(0,0x11,0)!=0x80070057u) return 19;
    u16 malformed[]={8,123,0,0,0};
    if (SHGetPathFromIDListW(malformed,path) || SHGetPathFromIDListW(0,path)) return 20;
    typedef u32 (*Directory)(char*,u32);
    handle kernel=GetModuleHandleW(W("kernel32"));
    Directory system=(Directory)GetProcAddress(kernel,"GetSystemDirectoryA");
    Directory root=(Directory)GetProcAddress(kernel,"GetSystemWindowsDirectoryA");
    Directory windows=(Directory)GetProcAddress(kernel,"GetWindowsDirectoryA");
    if (!system || !root || !windows) return 21;
    const char expected[]="C:\\Windows\\System32";
    char out[sizeof(expected)+1];
    out[0]='!';out[sizeof(expected)]='!';
    if (system(0,0)!=sizeof(expected) || system(out,sizeof(expected)-1)!=sizeof(expected) ||
        out[0]!='!' || system(out,sizeof(expected))!=sizeof(expected)-1 || out[sizeof(expected)]!='!') return 22;
    for (unsigned i=0;i<sizeof(expected);++i) if (expected[i]!=out[i])return 23;
    if (root(out,sizeof(out))!=10 || out[10] || windows(out,sizeof(out))!=10 || out[10])return 24;
    for (unsigned i=0;i<10;++i) if (expected[i]!=out[i])return 25;
    int n=0;
    u16** args=CommandLineToArgvW(W("\"prog dir\\app\" \"α β\" \"\" 42"),&n);
    if (!args || n!=4 || !same(args[0],W("prog dir\\app")) || !same(args[1],W("α β")) ||
        *args[2] || !same(args[3],W("42")) || LocalFree(args)) return 9;
    handle base=GetModuleHandleW(0), copy=0;
    if (!GetModuleHandleExW(6,(const u16*)&entry,&copy) || copy!=base) return 10;
    if (RtlPcToFileHeader((const void*)&entry,&copy)!=base || copy!=base) return 11;
    if (RtlPcToFileHeader((const void*)1,&copy) || copy) return 12;
    return PRINT("shell paths, argv and module addresses OK\n") ? 0 : 13;
}
