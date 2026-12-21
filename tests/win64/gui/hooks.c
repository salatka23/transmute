// Per-thread hooks operate on guest addresses. Mutating the CWPSTRUCT
// observation or suppressing CallNextHookEx cannot change SendMessage.
#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef u64 (*hookproc)(int,u64,u64);
typedef struct {
    u32 style;
    wndproc proc;
    int class_extra, window_extra;
    handle instance, icon, cursor, background;
    const u16 *menu_name, *class_name;
} window_class;
typedef struct { u64 l,w; u32 id; handle hwnd; } cwp;
typedef struct { u64 result; cwp message; } cwpret;
typedef struct {
    handle hwnd;
    u32 id;
    u64 w,l;
    u32 time;
    int x,y;
    u32 reserved;
} message;
_Static_assert(sizeof(cwp)==32 && sizeof(cwpret)==40, "Win64 hook layouts");
IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT u64 SendMessageTimeoutW(handle,u32,u64,u64,u32,u32,u64*);
IMPORT int ChangeWindowMessageFilterEx(handle,u32,u32,u32*);
IMPORT int PostMessageW(handle,u32,u64,u64);
IMPORT int GetMessageW(message*,handle,u32,u32);
IMPORT int PeekMessageW(message*,handle,u32,u32,u32);
IMPORT u64 DispatchMessageW(const message*);
IMPORT handle SetWindowsHookExW(int,hookproc,handle,u32);
IMPORT u64 CallNextHookEx(handle,int,u64,u64);
IMPORT int UnhookWindowsHookEx(handle);

enum { BEFORE=4, AFTER=12, OUTER=0x8001, INNER, STOP, LAST };
static window_class cls;
static handle target, newest;
static u32 visits, errors;
static const u64 mask=0x76543210abcdef00ull;

static u64 proc(handle h,u32 id,u64 w,u64 l) {
    if (id >= OUTER && id <= LAST) {
        visits=visits*10+3;
        return mask ^ w ^ l;
    }
    return DefWindowProcW(h,id,w,l);
}

static u64 earlier(int code,u64 current,u64 address) {
    cwp* m=(cwp*)address;
    if (code || !current || m->hwnd!=target || m->id<OUTER || m->id>LAST ||
        CallNextHookEx((handle)42,code,current,address)) ++errors;
    visits=visits*10+1;
    return mask;
}

static u64 later(int code,u64 current,u64 address) {
    cwp* m=(cwp*)address;
    if (code || !current || m->hwnd!=target) ++errors;
    visits=visits*10+2;
    if (m->id==STOP) return 7;
    if (m->id==OUTER) {
        if (m->w!=mask+1 || m->l!=mask+2 ||
            SendMessageW(target,INNER,12,34)!=(mask ^ 12 ^ 34) ||
            m->id!=OUTER || m->w!=mask+1 || !UnhookWindowsHookEx(newest)) ++errors;
    }
    if (CallNextHookEx(0,code,current,address)!=mask) ++errors;
    m->w=0;
    m->id=0;
    return 99;
}

// WH_GETMESSAGE sees the retrieved MSG and may change it in place.
static u32 retrieved, removed;
static u64 getter(int code,u64 removing,u64 address) {
    message* m=(message*)address;
    if (code || m->hwnd!=target || m->id!=LAST) ++errors;
    ++retrieved;
    removed+=(u32)removing;
    m->w+=100;
    return CallNextHookEx(0,code,removing,address);
}

static u64 after(int code,u64 current,u64 address) {
    cwpret* m=(cwpret*)address;
    if (code || !current || m->message.hwnd!=target ||
        m->result!=(mask ^ m->message.w ^ m->message.l)) ++errors;
    visits=visits*10+4;
    m->result=0;
    return CallNextHookEx(0,code,current,address);
}

int entry(void) {
    cls.instance=GetModuleHandleW(0);
    cls.proc=proc;
    cls.class_name=W("HookTest");
    if (!RegisterClassW(&cls)) return 1;
    target=CreateWindowExW(0,cls.class_name,W(""),0x80000000,0,0,40,30,0,0,cls.instance,0);
    u32 tid=GetCurrentThreadId();
    if (!target || !tid ||
        SetWindowsHookExW(BEFORE,earlier,cls.instance,0) || GetLastError()!=5 ||
        SetWindowsHookExW(BEFORE,earlier,0,0xffff) || GetLastError()!=1444 ||
        SetWindowsHookExW(99,earlier,0,tid) || GetLastError()!=1426 ||
        SetWindowsHookExW(BEFORE,0,0,tid) || GetLastError()!=1427) return 2;
    handle first=SetWindowsHookExW(BEFORE,earlier,0,tid);
    newest=SetWindowsHookExW(BEFORE,later,cls.instance,tid);
    handle last=SetWindowsHookExW(AFTER,after,cls.instance,tid);
    if (!first || !newest || !last || first==newest) return 3;
    if (SendMessageW(target,STOP,4,8)!=(mask ^ 4 ^ 8) || visits!=234 || errors) return 4;
    visits=0;
    // Newest-first, nested send, first observer, WNDPROC, return observer.
    if (SendMessageW(target,OUTER,mask+1,mask+2)!=(mask ^ 3) || visits!=22134134 || errors) return 5;
    if (UnhookWindowsHookEx(newest) || GetLastError()!=1404) return 6;
    visits=0;
    if (SendMessageW(target,LAST,1,2)!=(mask ^ 3) || visits!=134 || errors) return 7;
    // Same-queue calls are direct even when the timeout is zero. Its
    // success indicator and full-width LRESULT use separate channels.
    u64 result=0;
    visits=0;
    if (!SendMessageTimeoutW(target,LAST,11,12,2,0,&result) || result!=(mask ^ 7) ||
        visits!=134 || errors || SendMessageTimeoutW((handle)999,LAST,0,0,0,1,&result) ||
        GetLastError()!=1400) return 12;
    u32 filter[2]={8,99};
    if (!ChangeWindowMessageFilterEx(target,LAST,1,filter) || filter[1]!=0 ||
        !ChangeWindowMessageFilterEx(target,LAST,1,filter) || filter[1]!=1 ||
        !ChangeWindowMessageFilterEx(target,LAST,2,filter) || filter[1]!=0 ||
        !ChangeWindowMessageFilterEx(target,LAST,2,filter) || filter[1]!=2 ||
        !ChangeWindowMessageFilterEx(target,LAST,0,filter) || filter[1]!=0 ||
        ChangeWindowMessageFilterEx(target,LAST,4,0)) return 13;
    filter[0]=4;
    if (ChangeWindowMessageFilterEx(target,LAST,1,filter) || GetLastError()!=87) return 14;
    // A queued message is dispatched, not synchronously sent.
    visits=0;
    message event;
    if (!PostMessageW(target,LAST,2,4) || GetMessageW(&event,target,LAST,LAST)!=1 ||
        DispatchMessageW(&event)!=(mask ^ 6) || visits!=3 || errors) return 8;
    // PM_NOREMOVE, then GetMessage: two observations, one removal.
    handle getting=SetWindowsHookExW(3,getter,0,tid);
    handle idle=SetWindowsHookExW(11,earlier,0,tid);
    if (!getting || !idle || !PostMessageW(target,LAST,5,0) ||
        !PeekMessageW(&event,target,LAST,LAST,0) || event.w!=105 ||
        GetMessageW(&event,target,LAST,LAST)!=1 || event.w!=105 ||
        retrieved!=2 || removed!=1 || errors ||
        !UnhookWindowsHookEx(getting) || !UnhookWindowsHookEx(idle) ||
        UnhookWindowsHookEx(getting) || GetLastError()!=1404) return 15;
    if (!UnhookWindowsHookEx(first) || !UnhookWindowsHookEx(last)) return 9;
    visits=0;
    if (SendMessageW(target,LAST,3,7)!=(mask ^ 4) || visits!=3 || !DestroyWindow(target)) return 10;
    return PRINT("GUI thread hooks OK\n") ? 0 : 11;
}
