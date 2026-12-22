#include "api.h"

typedef struct { u32 d1; u16 d2,d3; u8 rest[8]; } guid;
typedef struct { u32 medium; handle data; handle release; } medium;
IMPORT u32 CoInitializeEx(void*,u32);
IMPORT u32 CoInitialize(void*);
IMPORT void CoUninitialize(void);
IMPORT u32 CoGetApartmentType(int*,int*);
IMPORT u32 OleInitialize(void*);
IMPORT void OleUninitialize(void);
IMPORT u32 RegisterDragDrop(handle,void*);
IMPORT u32 RevokeDragDrop(handle);
IMPORT u32 CoCreateGuid(guid*);
IMPORT int StringFromGUID2(const guid*,u16*,int);
IMPORT u32 StringFromCLSID(const guid*,u16**);
IMPORT u32 CLSIDFromString(const u16*,guid*);
IMPORT u32 IIDFromString(const u16*,guid*);
IMPORT void* CoTaskMemAlloc(u64);
IMPORT void* CoTaskMemRealloc(void*,u64);
IMPORT void CoTaskMemFree(void*);
IMPORT u32 CoCreateInstance(const guid*,void*,u32,const guid*,void**);
IMPORT void ReleaseStgMedium(medium*);

typedef struct {
    u32 style;
    u64 (*proc)(handle,u32,u64,u64);
    int cls_extra, wnd_extra;
    handle instance, icon, cursor, background;
    const u16 *menu_name, *class_name;
} window_class;
IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT int DestroyWindow(handle);

typedef struct { void** vtable; u32 refs, calls; } target;
static u32 addref(target* self) {
    // Recursing into native OLE from a guest vtable method must be safe.
    if (OleInitialize(0) != 1) return 0;
    OleUninitialize();
    ++self->calls;
    return ++self->refs;
}
static u32 release(target* self) { ++self->calls; return --self->refs; }
static void* methods[] = {0,addref,release};
static target drop = {methods,1,0};
static window_class cls;
static u64 proc(handle h,u32 id,u64 w,u64 l) { return DefWindowProcW(h,id,w,l); }
static u32 worker(void* ignored) {
    (void)ignored;
    int type = -1, qualifier = -1;
    if (CoInitializeEx(0,0) || CoGetApartmentType(&type,&qualifier) || type != 1 ||
        OleInitialize(0) != 0x80010106u || CoInitialize(0) != 0x80010106u) return 1;
    CoUninitialize();
    return 17;
}
static const guid known = {0x00112233,0x4455,0x6677,{0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff}};
static const u16 canonical[] = L"{00112233-4455-6677-8899-AABBCCDDEEFF}";
static int equal(const void* a,const void* b,unsigned n) {
    for (unsigned i=0; i<n; ++i) if (((const u8*)a)[i] != ((const u8*)b)[i]) return 0;
    return 1;
}
int entry(void) {
    u8* heap = CoTaskMemAlloc(12);
    if (!heap) return 1;
    heap[11] = 123;
    heap = CoTaskMemRealloc(heap,16384);
    if (!heap || heap[11] != 123) return 2;
    CoTaskMemFree(heap);
    guid parsed, generated;
    u16 text[40], *allocated = 0;
    if (CLSIDFromString(W("{00112233-4455-6677-8899-aabbccddeeff}"),&parsed) ||
        !equal(&parsed,&known,sizeof(known)) || StringFromGUID2(&parsed,text,38) ||
        StringFromGUID2(0,text,39) || StringFromGUID2(&parsed,text,39) != 39 || !equal(canonical,text,sizeof(canonical)) ||
        StringFromCLSID(&parsed,&allocated) || !allocated || !equal(allocated,text,sizeof(canonical))) return 3;
    CoTaskMemFree(allocated);
    if (!IIDFromString(W("malformed"),&parsed) || CoCreateGuid(&generated) ||
        (generated.d3 & 0xf000) != 0x4000 || (generated.rest[0] & 0xc0) != 0x80 ||
        StringFromGUID2(&generated,text,39) != 39 || IIDFromString(text,&parsed) ||
        !equal(&generated,&parsed,sizeof(generated))) return 4;
    int type = -1, qualifier = -1;
    if (CoGetApartmentType(&type,&qualifier) != 0x800401f0u || OleInitialize(0) ||
        OleInitialize(0) != 1 || CoInitialize(0) != 1 || CoInitializeEx(0,0) != 0x80010106u) return 5;
    CoUninitialize();
    OleUninitialize();
    if (CoGetApartmentType(&type,&qualifier) || type != 3 || qualifier) return 6;
    void* service = (void*)42;
    if (CoCreateInstance(&known,0,1,&known,&service) != 0x80040154u || service) return 7;
    handle thread = CreateThread(0,0,worker,0,0,0);
    u32 result = 0;
    if (!thread || WaitForSingleObject(thread,3000) || !GetExitCodeThread(thread,&result) ||
        result != 17 || !CloseHandle(thread)) return 8;
    cls.proc = proc;
    cls.instance = GetModuleHandleW(0);
    cls.class_name = W("GuestDragDrop");
    if (!RegisterClassW(&cls)) return 9;
    handle h = CreateWindowExW(0,cls.class_name,W("Editor"),0x80000000,0,0,50,50,0,0,cls.instance,0);
    if (!h || RegisterDragDrop(h,&drop) || drop.refs != 2 || RegisterDragDrop(h,&drop) != 0x80040101u ||
        RevokeDragDrop(h) || drop.refs != 1 || drop.calls != 2 || RevokeDragDrop(h) != 0x80040100u) return 10;
    medium m;
    m.medium = 1; m.data = 0; m.release = &drop;
    ReleaseStgMedium(&m);
    if (drop.refs || drop.calls != 3 || !DestroyWindow(h)) return 11;
    OleUninitialize();
    if (CoGetApartmentType(&type,&qualifier) != 0x800401f0u || CoInitializeEx(0,0)) return 12;
    CoUninitialize();
    return PRINT("COM apartments, GUIDs and reentrant drop target OK\n") ? 0 : 13;
}
