#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef u64 (*subproc)(handle,u32,u64,u64,u64,u64);
typedef struct {
    u32 style;
    wndproc proc;
    int class_extra, window_extra;
    handle instance, icon, cursor, background;
    const u16 *menu_name, *class_name;
} window_class;

IMPORT u16 RegisterClassW(const window_class*);
IMPORT int UnregisterClassW(const u16*,handle);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT int SetWindowSubclass(handle,subproc,u64,u64);
IMPORT int GetWindowSubclass(handle,subproc,u64,u64*);
IMPORT int RemoveWindowSubclass(handle,subproc,u64);
IMPORT u64 DefSubclassProc(handle,u32,u64,u64);
enum { OUTER=0x8001, INNER, NEXT, STOP };
static window_class cls;
static u64 visits;
static int errors;

static u64 proc(handle h,u32 id,u64 w,u64 l) {
    if (id >= OUTER && id <= STOP) {
        visits = 10 * visits + 9;
        return w + l;
    }
    return DefWindowProcW(h,id,w,l);
}

static u64 filter(handle h,u32 id,u64 w,u64 l,u64 key,u64 data) {
    if (id == 0x82 && !RemoveWindowSubclass(h,filter,key)) ++errors;
    if (id < OUTER || id > STOP) return DefSubclassProc(h,id,w,l);
    visits = 10 * visits + key;
    if (key == 1 && data != 0x76543210abcdef12ull) ++errors;
    if (key == 4 && id == STOP) return data;
    if (key == 3 && id == OUTER) {
        if (!RemoveWindowSubclass(h,filter,2) || !SetWindowSubclass(h,filter,4,0x4444444400000000ull))
            ++errors;
        if (SendMessageW(h,INNER,11,13) != 32 || !RemoveWindowSubclass(h,filter,3)) ++errors;
    }
    return key + DefSubclassProc(h,id,w,l);
}

int entry(void) {
    handle self = GetModuleHandleW(0);
    cls.proc = proc;
    cls.instance = self;
    cls.class_name = W("TransmuteSubclass");
    if (!RegisterClassW(&cls)) return 1;
    handle h = CreateWindowExW(0,cls.class_name,W("Editor"),0x80000000,0,0,200,40,0,0,self,0);
    if (!h || GetWindowSubclass(h,filter,1,0) || !SetWindowSubclass(h,filter,1,1) ||
        !SetWindowSubclass(h,filter,2,2) || !SetWindowSubclass(h,filter,3,3) ||
        !SetWindowSubclass(h,filter,1,0x76543210abcdef12ull)) return 2;
    u64 data=0;
    if (!GetWindowSubclass(h,filter,1,&data) || data != 0x76543210abcdef12ull ||
        !GetWindowSubclass(h,filter,2,0)) return 3;
    // Newest-first, nested send sees 4,3,1. The outer call skips removed 2
    // and does not invoke newly inserted 4 until the next message.
    if (SendMessageW(h,OUTER,5,7) != 16 || visits != 3431919 || errors) return 4;
    if (GetWindowSubclass(h,filter,2,0) || GetWindowSubclass(h,filter,3,0) ||
        !GetWindowSubclass(h,filter,4,0)) return 5;
    visits=0;
    if (SendMessageW(h,NEXT,10,20) != 35 || visits != 419 || errors) return 6;
    visits=0;
    if (SendMessageW(h,STOP,0,0) != 0x4444444400000000ull || visits != 4) return 7;
    if (!DestroyWindow(h) || errors || GetWindowSubclass(h,filter,4,0) ||
        !UnregisterClassW(cls.class_name,self)) return 8;
    return PRINT("GUI subclass chains OK\n") ? 0 : 9;
}
