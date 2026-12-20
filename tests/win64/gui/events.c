#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef void (*timerproc)(handle,u32,u64,u32);
typedef struct {
    u32 style;
    wndproc proc;
    int class_extra, window_extra;
    handle instance, icon, cursor, background;
    const u16 *menu_name, *class_name;
} window_class;
typedef struct { handle window; u32 id; u64 w,l; u32 time; int x,y; u32 reserved; } message;
typedef struct { u32 size, mask; int min, max; u32 page; int pos,track; } scroll;
typedef struct { int x,y; } point;
_Static_assert(sizeof(scroll) == 28 && sizeof(message) == 48,"Win64 queue records");

IMPORT u16 RegisterClassW(const window_class*);
IMPORT int UnregisterClassW(const u16*,handle);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT int GetMessageW(message*,handle,u32,u32);
IMPORT int PeekMessageW(message*,handle,u32,u32,u32);
IMPORT int PostMessageW(handle,u32,u64,u64);
IMPORT u64 DispatchMessageW(const message*);
IMPORT u32 GetMessageTime(void);
IMPORT u64 SetTimer(handle,u64,u32,timerproc);
IMPORT int KillTimer(handle,u64);
IMPORT int SetScrollInfo(handle,int,const scroll*,int);
IMPORT int GetScrollInfo(handle,int,scroll*);
IMPORT int SetScrollRange(handle,int,int,int,int);
IMPORT int GetScrollRange(handle,int,int*,int*);
IMPORT int SetScrollPos(handle,int,int,int);
IMPORT int GetScrollPos(handle,int);
IMPORT int ShowScrollBar(handle,int,int);
IMPORT int CreateCaret(handle,handle,int,int);
IMPORT int ShowCaret(handle);
IMPORT int HideCaret(handle);
IMPORT int GetCaretPos(point*);
IMPORT int SetCaretPos(int,int);
IMPORT int DestroyCaret(void);
IMPORT short GetKeyState(int);
IMPORT int GetKeyboardState(u8*);
IMPORT handle GetKeyboardLayout(u32);
IMPORT int GetKeyboardLayoutNameW(u16*);
IMPORT int GetKeyboardLayoutList(int,handle*);
IMPORT u32 MapVirtualKeyW(u32,u32);
IMPORT int ToAscii(u32,u32,const u8*,u16*,u32);
IMPORT int ToUnicode(u32,u32,const u8*,u16*,int,u32);
IMPORT int TranslateMessage(const message*);

static window_class cls;
static scroll info = {28,7,-4,100,10,1000,0};
static int timers,callbacks;
static u8 keys[256];

static void tick(handle h,u32 id,u64 which,u32 millis) {
    if (!h && id == 0x113 && millis == GetMessageTime() && KillTimer(0,which)) ++callbacks;
}

static u64 proc(handle h,u32 id,u64 w,u64 l) {
    if (id == 0x113 && w == 0x1234567887654321ull && !l && KillTimer(h,w)) {
        ++timers;
        return 73;
    }
    return DefWindowProcW(h,id,w,l);
}

int entry(void) {
    handle self = GetModuleHandleW(0);
    cls.proc = proc;
    cls.instance = self;
    cls.class_name = W("TransmuteEventHost");
    if (!RegisterClassW(&cls)) return 1;
    handle h = CreateWindowExW(0,cls.class_name,W("Editor"),0x80300000,0,0,200,40,0,0,self,0);
    // Effective upper limit is max - max(page - 1, 0), inclusive.
    if (!h || SetScrollInfo(h,1,&info,0) != 91 || GetScrollPos(h,1) != 91 ||
        SetScrollPos(h,1,-100,0) != 91 || GetScrollPos(h,1) != -4) return 2;
    info.mask = 0x17;
    if (!GetScrollInfo(h,1,&info) || info.pos != -4 || info.min != -4 ||
        info.max != 100 || info.page != 10 || info.track != -4) return 3;
    if (!SetScrollRange(h,1,7,9,0) || !GetScrollInfo(h,1,&info) || info.page != 3 || info.pos != 7)
        return 4;
    int low,high;
    if (!SetScrollRange(h,0,10,90000,0) || !GetScrollRange(h,0,&low,&high) || low != 10 ||
        high != 90000 || !ShowScrollBar(h,3,0) || GetScrollPos(h,1) != 7) return 5;
    info.size = 23;
    if (GetScrollInfo(h,1,&info)) return 6;
    point p;
    if (!CreateCaret(h,0,2,12) || !SetCaretPos(-2,15) || !GetCaretPos(&p) ||
        p.x != -2 || p.y != 15 || !ShowCaret(h) || !HideCaret(h) || !DestroyCaret()) return 7;
    message m;
    if (!PostMessageW(h,0x100,'X',1) || !PostMessageW(h,0x101,'X',1) ||
        !PeekMessageW(&m,h,0x100,0x101,0) || GetKeyState('X') < 0 ||
        GetMessageW(&m,h,0x100,0x101) != 1 || m.id != 0x100 || GetKeyState('X') >= 0 ||
        !GetKeyboardState(keys) || !(keys['X'] & 128) || GetMessageTime() != m.time ||
        GetMessageW(&m,h,0x100,0x101) != 1 || m.id != 0x101 || GetKeyState('X') < 0) return 8;
    handle layout;
    u16 name[9], ch=0;
    if (GetKeyboardLayoutList(0,0)!=1 || GetKeyboardLayoutList(1,&layout)!=1 ||
        GetKeyboardLayout(0)!=layout || ((u64)layout&0xffff)!=0x409 ||
        !GetKeyboardLayoutNameW(name)) return 15;
    for (int i=0;i<9;++i) if (name[i]!=W("00000409")[i]) return 16;
    // Independent US set-1 scan codes, including extended right Control.
    if (MapVirtualKeyW('A',0)!=0x1e || MapVirtualKeyW(0x1e,1)!='A' ||
        MapVirtualKeyW(0x36,3)!=0xa1 || MapVirtualKeyW(0x36,1)!=0x10 ||
        MapVirtualKeyW(0xe01d,3)!=0xa3 || MapVirtualKeyW(0xa3,4)!=0xe01d ||
        MapVirtualKeyW('X',2)!='X' || MapVirtualKeyW(0xbf,2)!='/' || MapVirtualKeyW(0xff,0)) return 17;
    if (ToAscii('A',0x1e,keys,&ch,0)!=1 || ch!='a') return 18;
    keys[0x10]=128;
    if (ToAscii('1',2,keys,&ch,0)!=1 || ch!='!' ||
        ToUnicode(0xbf,0x35,keys,&ch,1,0)!=1 || ch!='?') return 19;
    keys[0x14]=1;
    if (ToAscii('A',0x1e,keys,&ch,0)!=1 || ch!='a') return 20;
    keys[0x10]=0; keys[0x11]=128;
    if (ToAscii('C',0x2e,keys,&ch,0)!=1 || ch!=3 ||
        ToAscii(0x70,0x3b,keys,&ch,0)) return 21;
    if (!PostMessageW(h,0x100,0x10,1) || !PostMessageW(h,0x100,0xbf,1) ||
        GetMessageW(&m,h,0x100,0x100)!=1 || !TranslateMessage(&m) ||
        GetMessageW(&m,h,0x100,0x100)!=1 || !TranslateMessage(&m) ||
        !PeekMessageW(&m,h,0x102,0x102,1) || m.w!='?') return 22;
    const u64 tag = 0x1234567887654321ull;
    if (SetTimer(h,tag,20000,tick) != tag || SetTimer(h,tag,1,0) != tag ||
        !PostMessageW(h,0x8002,0,0) || GetMessageW(&m,0,0,0) != 1 || m.id != 0x8002) return 9;
    if (GetMessageW(&m,h,0x113,0x113) != 1 || m.window != h || m.id != 0x113 || m.w != tag ||
        m.l || DispatchMessageW(&m) != 73 || timers != 1 || KillTimer(h,tag)) return 10;
    u64 token = SetTimer(0,0,1,tick);
    if (!token || GetMessageW(&m,(handle)-1,0x113,0x113) != 1 || m.window || m.w != token ||
        m.l != (u64)tick || m.time != GetMessageTime()) return 11;
    DispatchMessageW(&m);
    if (callbacks != 1 || KillTimer(0,token)) return 12;
    if (!SetTimer(h,7,10,0) || !DestroyWindow(h) || KillTimer(h,7) ||
        !UnregisterClassW(cls.class_name,self)) return 13;
    return PRINT("GUI timers and scroll state OK\n") ? 0 : 14;
}
