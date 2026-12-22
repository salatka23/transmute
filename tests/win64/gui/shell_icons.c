#include "api.h"

typedef struct { handle icon; int index; u32 attrs; u16 display[260],type[80]; } info_w;
typedef struct { handle icon; int index; u32 attrs; char display[260],type[80]; } info_a;
typedef struct { u32 size; handle icon; int system,index; u16 path[260]; } stock;
typedef struct { int icon; u32 x,y; handle mask,color; } icon_info;
typedef struct { int type,w,h,stride; u16 planes,depth; void* bits; } bitmap;
_Static_assert(sizeof(info_w)==696 && sizeof(info_a)==360 &&
               sizeof(stock)==544 && sizeof(icon_info)==32 && sizeof(bitmap)==32,"Win64 layout");
IMPORT u64 SHGetFileInfoW(const void*,u32,info_w*,u32,u32);
IMPORT u64 SHGetFileInfoA(const char*,u32,info_a*,u32,u32);
IMPORT u32 SHGetStockIconInfo(u32,u32,stock*);
IMPORT u32 SHGetSpecialFolderLocation(handle,int,handle*);
IMPORT u32 CoInitialize(void*);
IMPORT void CoUninitialize(void);
IMPORT void CoTaskMemFree(void*);
IMPORT int ImageList_GetImageCount(handle);
IMPORT int ImageList_GetIconSize(handle,int*,int*);
IMPORT int ImageList_SetIconSize(handle,int,int);
IMPORT handle ImageList_GetIcon(handle,int,u32);
IMPORT int ImageList_ReplaceIcon(handle,int,handle);
IMPORT int ImageList_Draw(handle,int,handle,int,int,u32);
IMPORT int ImageList_Remove(handle,int);
IMPORT int ImageList_Destroy(handle);
IMPORT int GetIconInfo(handle,icon_info*);
IMPORT int GetSystemMetrics(int);
IMPORT int DestroyIcon(handle);
IMPORT int DrawIconEx(handle,int,int,handle,int,int,u32,handle,u32);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);
IMPORT handle CreateCompatibleBitmap(handle,int,int);
IMPORT int GetObjectW(handle,int,void*);
IMPORT handle SelectObject(handle,handle);
IMPORT int DeleteObject(handle);
IMPORT u32 GetPixel(handle,int,int);
IMPORT int PatBlt(handle,int,int,int,int,u32);

enum {
    small=1, openFolder=2, pidl=8, assume=16, overlayIndex=64, icon=0x100, display=0x200,
    type=0x400, attrs=0x800, location=0x1000, executable=0x2000, list=0x4000, link=0x8000,
    selected=0x10000, mask=0x20000, folder=0x20000000, filesystem=0x40000000,
    hasFolders=0x80000000, attributeDir=0x10, normal=0x80
};
static info_w w;
static info_a a;
static stock st;
static handle little,big;
static int textIndex,folderIndex;
#define DOCS W("C:\\Docs Ω")
#define SAMPLE W("C:\\Docs Ω\\🌱.txt")

static int same(const u16* x,const u16* y) {
    while (*x==*y) { if (!*x) return 1; ++x; ++y; }
    return 0;
}
static int narrow(const char* x,const char* y) {
    while (*x==*y) { if (!*x) return 1; ++x; ++y; }
    return 0;
}
static int dimensions(handle i,int size) {
    icon_info ii;
    bitmap bits;
    return GetIconInfo(i,&ii) && ii.icon && ii.x==(u32)size/2 && ii.y==(u32)size/2 &&
           GetObjectW(ii.color,sizeof(bits),&bits)==sizeof(bits) &&
           bits.w==size && bits.h==size && bits.depth==32 &&
           GetObjectW(ii.mask,sizeof(bits),&bits)==sizeof(bits) &&
           bits.w==size && bits.h==size && bits.depth==1 &&
           DeleteObject(ii.mask) && DeleteObject(ii.color);
}

static u32 lookup(void* unused) {
    (void)unused;
    if (CoInitialize(0)) return 1;
    for (int i=0;i<32;++i) {
        info_a item;
        handle h=(handle)SHGetFileInfoA(".TXT",normal,&item,sizeof(item),assume|list|small|type|icon);
        if (h!=little || item.index!=textIndex || !item.icon || !narrow(item.type,"Text Document") ||
            !DestroyIcon(item.icon)) return 2;
    }
    CoUninitialize();
    return 0;
}

static int file_types(void) {
    little=(handle)SHGetFileInfoW(SAMPLE,0,&w,sizeof(w),icon|list|small|display|type|attrs);
    if (!little || !w.icon || w.index<0 || !same(w.display,W("🌱.txt")) ||
        !same(w.type,W("Text Document")) || !(w.attrs&filesystem) || (w.attrs&folder)) return 1;
    textIndex=w.index;
    if (!dimensions(w.icon,16) || GetSystemMetrics(49)!=16 || !DestroyIcon(w.icon) ||
        DestroyIcon(w.icon) || GetLastError()!=1414) return 2;
    if (SHGetFileInfoA("C:\\Docs Ω\\🌱.txt",0,&a,sizeof(a),list|display|type|small)!=(u64)little ||
        a.index!=textIndex || !narrow(a.display,"🌱.txt") || !narrow(a.type,"Text Document")) return 3;
    big=(handle)SHGetFileInfoW(DOCS,0,&w,sizeof(w),icon|list|type|display|attrs);
    if (!big || big==little || !same(w.display,W("Docs Ω")) || !same(w.type,W("File folder")) ||
        (w.attrs&(folder|filesystem|hasFolders))!=(folder|filesystem|hasFolders) ||
        w.index==textIndex || !dimensions(w.icon,32) || GetSystemMetrics(11)!=32 || !DestroyIcon(w.icon))
        return 4;
    folderIndex=w.index;
    w.attrs=folder|filesystem;
    if (!SHGetFileInfoW(SAMPLE,0,&w,sizeof(w),attrs|mask) || w.attrs!=filesystem) return 5;
    w.attrs=folder|filesystem;
    if (!SHGetFileInfoW(DOCS,0,&w,sizeof(w),attrs|mask) || w.attrs!=(folder|filesystem)) return 6;
    if (SHGetFileInfoW(W("unmapped.xyz"),normal,&w,sizeof(w),display|type) ||
        GetLastError()!=2) return 7;
    // USEFILEATTRIBUTES only classifies the string, even on an unmapped drive.
    if (!SHGetFileInfoW(W("X:\\absent.xyz"),normal,&w,sizeof(w),display|type|assume) ||
        !same(w.display,W("absent.xyz")) || !same(w.type,W("XYZ File"))) return 8;
    if ((handle)SHGetFileInfoW(W("any"),attributeDir,&w,sizeof(w),list|small|assume)!=little ||
        w.index!=folderIndex ||
        (handle)SHGetFileInfoW(W("any"),attributeDir,&w,sizeof(w),list|small|assume|openFolder)!=little ||
        w.index==folderIndex) return 9;
    if (!SHGetFileInfoW(SAMPLE,0,&w,sizeof(w),location) ||
        !same(w.display,W("C:\\Windows\\System32\\shell32.dll")) || w.index<0) return 10;
    if (SHGetFileInfoW(W("app.exe"),0,0,0,executable)!=0x0a034550u ||
        SHGetFileInfoA("console.exe",0,0,0,executable)!=0x4550u ||
        SHGetFileInfoW(SAMPLE,0,0,0,executable)) return 11;
    handle id=0;
    if (SHGetSpecialFolderLocation(0,0x11,&id) || !id ||
        !SHGetFileInfoW(id,0,&w,sizeof(w),pidl|attrs|display|type) ||
        !same(w.display,W("This PC")) || !(w.attrs&folder) || (w.attrs&filesystem)) return 12;
    CoTaskMemFree(id);
    return 0;
}

static int images(void) {
    int width=0,height=0;
    if (!ImageList_GetIconSize(little,&width,&height) || width!=16 || height!=16 ||
        !ImageList_GetIconSize(big,&width,&height) || width!=32 || height!=32) return 13;
    int count=ImageList_GetImageCount(little);
    if (count<=textIndex || count<=folderIndex || ImageList_GetImageCount(big)!=count ||
        ImageList_GetIcon(little,count,0)) return 14;
    handle i=ImageList_GetIcon(little,folderIndex,0);
    if (!i || !dimensions(i,16) || ImageList_Destroy(little) || ImageList_Remove(little,0) ||
        ImageList_SetIconSize(little,8,8) || ImageList_ReplaceIcon(little,0,i)!=-1 ||
        ImageList_GetImageCount(little)!=count) return 15;
    st.size=sizeof(st);
    if (SHGetStockIconInfo(3,icon|list|small,&st) || !st.icon || st.icon==i || st.system!=folderIndex ||
        !dimensions(st.icon,16)) return 16;
    handle screen=GetDC(0),dc=CreateCompatibleDC(screen),bmp=CreateCompatibleBitmap(screen,64,16);
    handle old=SelectObject(dc,bmp);
    if (!screen || !dc || !bmp || !old || !PatBlt(dc,0,0,64,16,0x00ff0062)) return 17;
    if (!DrawIconEx(dc,0,0,i,16,16,0,0,3) || !ImageList_Draw(little,folderIndex,dc,16,0,1) ||
        !DrawIconEx(dc,32,0,st.icon,16,16,0,0,3)) return 18;
    // The clean-room folder glyph has a transparent corner and amber interior.
    for (int x=0;x<48;x+=16)
        if (GetPixel(dc,x,0)!=0xffffff || GetPixel(dc,x+8,8)!=0x55c5ff) return 19;
    typedef handle (*copy_icon)(handle);
    copy_icon copy=(copy_icon)GetProcAddress(GetModuleHandleW(W("user32.dll")),"CopyIcon");
    if (!copy) return 36;
    handle duplicate=copy(i);
    if (!duplicate || duplicate==i || !DestroyIcon(i) || !DestroyIcon(st.icon) ||
        !dimensions(duplicate,16) || !DestroyIcon(duplicate) || copy(i)) return 20;
    if (SHGetStockIconInfo(3,icon|small|selected,&st) ||
        !DrawIconEx(dc,48,0,st.icon,16,16,0,0,3) || GetPixel(dc,56,8)==0x55c5ff ||
        !DestroyIcon(st.icon)) return 21;
    if (!SHGetFileInfoW(SAMPLE,0,&w,sizeof(w),icon|small|link|overlayIndex) ||
        !w.icon || !(w.index>>24) || !DestroyIcon(w.icon)) return 22;
    if (SelectObject(dc,old)!=bmp || !DeleteObject(bmp) || !DeleteDC(dc) || !ReleaseDC(0,screen))
        return 23;
    return 0;
}

static int invalid(void) {
    w.index=12345;
    if (SHGetFileInfoW(SAMPLE,0,&w,sizeof(w)-1,list) || GetLastError()!=87 || w.index!=12345 ||
        SHGetFileInfoA("test",0,&a,355,display) || SHGetFileInfoW(0,0,&w,sizeof(w),icon) ||
        SHGetFileInfoW(SAMPLE,0,0,0,icon)) return 24;
    if (SHGetFileInfoW(SAMPLE,normal,&w,sizeof(w),assume|attrs) ||
        SHGetFileInfoW(SAMPLE,normal,&w,sizeof(w),assume|executable) ||
        SHGetFileInfoW(SAMPLE,normal,&w,sizeof(w),assume|pidl) ||
        SHGetFileInfoW(SAMPLE,0,&w,sizeof(w),executable|display) ||
        SHGetFileInfoW(SAMPLE,0,&w,sizeof(w),icon|attrs|mask)) return 25;
    if (SHGetFileInfoW(W("escape"),0,&w,sizeof(w),list) || GetLastError()!=5 ||
        SHGetFileInfoW(W("..\\outside"),0,&w,sizeof(w),display) || GetLastError()!=2) return 26;
    st.size=sizeof(st)-1;
    if (SHGetStockIconInfo(3,icon,&st)!=0x80070057u) return 27;
    st.size=sizeof(st);
    if (SHGetStockIconInfo(0xffff,icon,&st)!=0x80070057u || SHGetStockIconInfo(3,0,&st) ||
        st.index<0 || !same(st.path,W("C:\\Windows\\System32\\shell32.dll"))) return 28;
    u8* mem=VirtualAlloc(0,8192,MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE);
    u32 old=0;
    if (!mem || !VirtualProtect(mem+4096,4096,PAGE_READONLY,&old)) return 29;
    mem[4095]=42;
    if (SHGetFileInfoW(SAMPLE,0,(info_w*)(mem+4096-24),sizeof(w),icon|list|display) ||
        GetLastError()!=998 || mem[4095]!=42 || !VirtualFree(mem,0,MEM_RELEASE)) return 30;
    return 0;
}

u32 entry(void) {
    if (CoInitialize(0)) return 31;
    int code=file_types();
    if (code) return code;
    code=images();
    if (code) return code;
    code=invalid();
    if (code) return code;
    u32 status=0;
    handle t=CreateThread(0,0,lookup,0,0,0);
    if (!t || WaitForSingleObject(t,5000) || !GetExitCodeThread(t,&status) ||
        status || !CloseHandle(t)) return 32+status;
    CoUninitialize();
    return PRINT("GUI shell icons and file types OK\n") ? 0 : 35;
}
