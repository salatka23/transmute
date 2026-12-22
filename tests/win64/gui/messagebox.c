// The caller must explicitly select an available button. The owner and
// thread hook independently observe the modal lifetime and command source.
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
typedef struct {
    u32 size;
    handle parent,instance;
    const u16 *text,*caption;
    u32 style;
    const u16 *icon;
    u64 help;
    void *callback;
    u32 language;
} params;
_Static_assert(sizeof(params)==80, "Win64 MSGBOXPARAMS");
IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT handle SetWindowsHookExW(int,hookproc,handle,u32);
IMPORT u64 CallNextHookEx(handle,int,u64,u64);
IMPORT int UnhookWindowsHookEx(handle);
IMPORT int IsWindowEnabled(handle);
IMPORT int IsWindowVisible(handle);
IMPORT handle GetWindow(handle,u32);
IMPORT handle GetDlgItem(handle,int);
IMPORT int GetWindowTextW(handle,u16*,int);
IMPORT int GetClassNameA(handle,char*,int);
IMPORT int MessageBoxW(handle,const u16*,const u16*,u32);
IMPORT int MessageBoxA(handle,const char*,const char*,u32);
IMPORT int MessageBoxExW(handle,const u16*,const u16*,u32,u16);
IMPORT int MessageBoxIndirectW(const params*);
IMPORT int MessageBoxTimeoutW(handle,const u16*,const u16*,u32,u16,u32);

static window_class cls;
static handle owner,dialog;
static int errors,changes,shown,clicks;
static const int expected[]={7,2,11,5};
static u16 title[32];
static params settings;

static u64 proc(handle h,u32 id,u64 w,u64 l) {
    if (id==10) { // WM_ENABLE
        if (!!w!=(changes&1) || !!IsWindowEnabled(h)!=!!w) ++errors;
        ++changes;
    }
    return DefWindowProcW(h,id,w,l);
}

static u64 observe(int code,u64 current,u64 address) {
    cwp* m=(cwp*)address;
    if (m->id==24 && m->w) {
        char name[16];
        if (GetClassNameA(m->hwnd,name,16)==6 && name[0]=='#') {
            dialog=m->hwnd;
            if (shown>=4 || GetWindow(dialog,4)!=owner || IsWindowEnabled(owner) ||
                !IsWindowVisible(dialog) || !GetDlgItem(dialog,expected[shown]) ||
                !GetWindowTextW(dialog,title,32)) ++errors;
            if ((shown==0 && title[0]!=0x3a9) || (shown==1 && title[0]!='E')) ++errors;
            ++shown;
        }
    }
    if (m->id==0x111 && m->hwnd==dialog) {
        if (clicks>=4 || m->w!=(u32)expected[clicks] ||
            (handle)m->l!=GetDlgItem(dialog,expected[clicks])) ++errors;
        ++clicks;
    }
    return CallNextHookEx(0,code,current,address);
}

// Nobody answers a box that closes itself.
static int timed_out(void) {
    return MessageBoxTimeoutW(owner,W("Wait"),W("Timeout"),1,0,60)==32000 && IsWindowEnabled(owner);
}

int entry(void) {
    cls.instance=GetModuleHandleW(0);
    cls.proc=proc;
    cls.class_name=W("ModalOwner");
    if (!RegisterClassW(&cls)) return 1;
    owner=CreateWindowExW(0,cls.class_name,W("Editor"),0x90000000,0,0,100,50,0,0,cls.instance,0);
    handle hook=SetWindowsHookExW(4,observe,cls.instance,GetCurrentThreadId());
    if (!owner || !hook) return 2;
    if (MessageBoxW((handle)999,W("Invalid"),0,4) || GetLastError()!=1400 ||
        MessageBoxW(owner,W("Invalid"),0,15) || GetLastError()!=87 ||
        MessageBoxIndirectW(&settings) || GetLastError()!=87) return 3;
    // IDNO is absent in MB_OK. This must not consume any queued answer.
    if (MessageBoxW(owner,W("Confirm"),0,0) || GetLastError()!=1459 || changes || shown) return 4;
    int answer=MessageBoxW(owner,W("Save?"),W("\u03a9"),0x124);
    if (!answer) {
        if (GetLastError()!=1459 || shown || changes || !IsWindowEnabled(owner) ||
            !UnhookWindowsHookEx(hook) || !timed_out() || !DestroyWindow(owner)) return 5;
        return PRINT("GUI dialog requires selection OK\n") ? 0 : 6;
    }
    if (answer!=7 || MessageBoxA(owner,"Continue?",0,1)!=2 ||
        MessageBoxExW(owner,W("Retry?"),W("Open"),6,0x409)!=11) return 7;
    settings.size=sizeof(settings);
    settings.parent=owner;
    settings.text=W("Retry?");
    settings.caption=W("Save");
    settings.style=2;
    if (MessageBoxIndirectW(&settings)!=5 || changes!=8 || shown!=4 || clicks!=4 || errors ||
        !IsWindowEnabled(owner) || !UnhookWindowsHookEx(hook) || !timed_out() || !DestroyWindow(owner)) return 8;
    return PRINT("GUI dialog choices OK\n") ? 0 : 9;
}
