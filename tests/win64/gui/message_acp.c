#include "api.h"

// The guest process uses UTF-8 for CP_ACP. Verify the public Win64 ABI at
// both ends of a send, including callbacks made inside the conversion.
typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style;
    wndproc proc;
    int class_extra, window_extra;
    handle instance, icon, cursor, background;
    const void *menu_name, *class_name;
} window_class;
typedef struct { handle window; u32 id; u64 w,l; u32 time; int x,y; u32 tail; } message;
_Static_assert(sizeof(message)==48 && sizeof(window_class)==72,"Win64 MSG and WNDCLASS");

IMPORT u16 RegisterClassW(const window_class*);
IMPORT u16 RegisterClassA(const window_class*);
IMPORT int UnregisterClassW(const u16*,handle);
IMPORT int UnregisterClassA(const char*,handle);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT handle CreateWindowExA(u32,const char*,const char*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT u64 DefWindowProcA(handle,u32,u64,u64);
IMPORT u64 CallWindowProcA(u64,handle,u32,u64,u64);
IMPORT int DestroyWindow(handle);
IMPORT int IsWindowUnicode(handle);
IMPORT int SetWindowTextA(handle,const char*);
IMPORT int SetWindowTextW(handle,const u16*);
IMPORT int GetWindowTextA(handle,char*,int);
IMPORT int GetWindowTextW(handle,u16*,int);
IMPORT int GetWindowTextLengthA(handle);
IMPORT int GetWindowTextLengthW(handle);
IMPORT handle FindWindowA(const char*,const char*);
IMPORT handle FindWindowExA(handle,handle,const char*,const char*);
IMPORT handle FindWindowW(const u16*,const u16*);
IMPORT u32 RegisterWindowMessageW(const u16*);
IMPORT u32 RegisterWindowMessageA(const char*);
IMPORT u64 GetWindowLongPtrA(handle,int);
IMPORT u64 GetWindowLongPtrW(handle,int);
IMPORT u64 SetWindowLongPtrA(handle,int,u64);
IMPORT u32 GetWindowLongA(handle,int);
IMPORT u32 SetWindowLongA(handle,int,u32);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT u64 SendMessageA(handle,u32,u64,u64);
IMPORT int SendMessageTimeoutA(handle,u32,u64,u64,u32,u32,u64*);
IMPORT int PostMessageW(handle,u32,u64,u64);
IMPORT int PostMessageA(handle,u32,u64,u64);
IMPORT int GetMessageW(message*,handle,u32,u32);
IMPORT int PeekMessageA(message*,handle,u32,u32,u32);
IMPORT int GetMessageA(message*,handle,u32,u32);
IMPORT u64 DispatchMessageA(const message*);
IMPORT u64 DispatchMessageW(const message*);
IMPORT void PostQuitMessage(int);
IMPORT int GetClassNameW(handle,u16*,int);
IMPORT handle CreatePopupMenu(void);
IMPORT int DestroyMenu(handle);
IMPORT int AppendMenuA(handle,u32,u64,const char*);
IMPORT int GetMenuStringW(handle,u32,u16*,int,u32);

#define U(msg,w,l) SendMessageW(wide,msg,(u64)(w),(u64)(l))
#define A(msg,w,l) SendMessageA(wide,msg,(u64)(w),(u64)(l))
#define TAG 0x1234567887654321ull
#define TITLE "AΩ雪\U0001f600Z"
#define WTITLE W("AΩ雪\U0001f600Z")
static window_class cls;
static handle wide,ansi;
static int failed,nest,observed,custom;
static u32 registered;
static char bytes[64];
static u16 units[64];
static u8 received[16];
static unsigned received_count;
static const u8 encoded[]={0xce,0xa9,0xf0,0x9f,0x98,0x80};

static int same_a(const char* x,const char* y) {
    if (!x || !y) return x==y;
    while (*x && *x==*y) { ++x; ++y; }
    return *x==*y;
}
static int same_w(const u16* x,const u16* y) {
    if (!x || !y) return x==y;
    while (*x && *x==*y) { ++x; ++y; }
    return *x==*y;
}

static u64 ansi_proc(handle h,u32 id,u64 w,u64 l) {
    if (id==12 && nest) {
        if (!same_a((const char*)l,"inner-Ω") || A(registered,TAG,3)!=TAG+3 ||
            !same_a((const char*)l,"inner-Ω")) failed=1;
        ++observed;
    }
    if (id==0x102) {
        if (w>255 || received_count>=sizeof(received)) { failed=2; return 0; }
        received[received_count++]=(u8)w;
        return 0;
    }
    if (id==registered) return w+l;
    return DefWindowProcA(h,id,w,l);
}

static u64 saved;
static int wrapped;
static u64 ansi_subclass(handle h,u32 id,u64 w,u64 l) {
    if (id==12) {
        if (!same_a((const char*)l,"wrapped-λ")) failed=4;
        ++wrapped;
    }
    return CallWindowProcA(saved,h,id,w,l);
}

static u64 wide_proc(handle h,u32 id,u64 w,u64 l) {
    if (id==12 && nest) {
        if (!same_w((const u16*)l,WTITLE) || !SendMessageW(ansi,12,0,(u64)W("inner-Ω")) ||
            !same_w((const u16*)l,WTITLE)) failed=3;
        ++observed;
    }
    if (custom && id==13 && w>=2) {
        ((u16*)l)[0]=0x96ea;
        ((u16*)l)[1]=0;
        return 1;
    }
    if (custom && id==14) return 1;
    if (id==registered) return w+l;
    return DefWindowProcW(h,id,w,l);
}

int entry(void) {
    handle self=GetModuleHandleW(0);
    cls.instance=self;
    cls.proc=wide_proc; cls.class_name=W("Wide-雪");
    if (!RegisterClassW(&cls)) return 1;
    cls.proc=ansi_proc; cls.class_name="Ansi-π";
    if (!RegisterClassA(&cls)) return 2;
    registered=RegisterWindowMessageA("Guest-λ");
    if (registered<0xc000 || registered!=RegisterWindowMessageW(W("Guest-λ"))) return 3;
    wide=CreateWindowExA(0,"Wide-雪","start-Ω",0,0,0,210,90,0,0,self,0);
    ansi=CreateWindowExW(0,W("Ansi-π"),W("wide-雪"),0,0,0,210,90,0,0,self,0);
    if (!wide || !ansi || !IsWindowUnicode(wide) || IsWindowUnicode(ansi)) return 4;
    if (FindWindowA("Wide-雪","start-Ω")!=wide || FindWindowW(W("Ansi-π"),W("wide-雪"))!=ansi)
        return 5;
    handle edit=CreateWindowExW(0,W("Edit"),W("field"),0x40000000,0,0,200,30,wide,(handle)7,self,0);
    if (!edit || FindWindowExA(wide,0,"Edit","field")!=edit) return 6;
    if (SetWindowLongPtrA(wide,-21,TAG) || GetWindowLongPtrW(wide,-21)!=TAG ||
        GetWindowLongPtrA(wide,-21)!=TAG) return 7;
    // Style 0 makes an overlapped window: it gets WS_CAPTION and WS_CLIPSIBLINGS,
    // and the second cannot be removed.
    if (GetWindowLongA(wide,-16)!=0x04c00000 || SetWindowLongA(wide,-16,1)!=0x04c00000 ||
        GetWindowLongA(wide,-16)!=0x04000001) return 7;
    nest=1;
    if (!A(12,0,TITLE) || failed || observed!=2) return 8;
    nest=0;
    if (GetWindowTextLengthA(wide)!=11 || GetWindowTextLengthW(wide)!=6 || A(14,0,0)!=11 ||
        U(14,0,0)!=6 || GetWindowTextW(ansi,units,64)!=7 || !same_w(units,W("inner-Ω"))) return 9;
    if (!SetWindowTextW(ansi,WTITLE) || GetWindowTextLengthA(ansi)!=11 ||
        GetWindowTextLengthW(ansi)!=6 || GetWindowTextW(ansi,units,64)!=6 || !same_w(units,WTITLE))
        return 10;
    if (!SetWindowTextA(ansi,TITLE) || GetWindowTextA(ansi,bytes,64)!=11 || !same_a(bytes,TITLE))
        return 11;
    // Truncation counts CP_ACP bytes, leaves a NUL and never splits a sequence.
    bytes[3]=0x55;
    if (GetWindowTextA(wide,bytes,3)!=1 || !same_a(bytes,"A") || bytes[3]!=0x55) return 12;
    bytes[6]=0x56;
    if (A(13,6,bytes)!=3 || !same_a(bytes,"AΩ") || bytes[6]!=0x56) return 13;
    bytes[0]=0x66;
    if (A(13,0,bytes) || bytes[0]!=0x66) return 14;
    u64 result=0;
    if (!SendMessageTimeoutA(wide,13,64,(u64)bytes,0,100,&result) || result!=11 ||
        !same_a(bytes,TITLE)) return 15;
    custom=1;
    if (GetWindowTextA(wide,bytes,64)!=3 || !same_a(bytes,"雪") || GetWindowTextLengthA(wide)!=3)
        return 16;
    custom=0;
    SendMessageW(edit,0xb1,0,-1);
    SendMessageA(edit,0xc2,1,(u64)"α");
    if (GetWindowTextW(edit,units,64)!=1 || units[0]!=0x3b1 || units[1]) return 17;
    CallWindowProcA(GetWindowLongPtrA(edit,-4),edit,0xc2,1,(u64)"β");
    if (GetWindowTextA(edit,bytes,64)!=4 || !same_a(bytes,"αβ")) return 18;
    if (PostMessageA(edit,12,0,(u64)"bad") || GetLastError()!=1159 ||
        PostMessageW(edit,13,64,(u64)units) || GetLastError()!=1159) return 19;
    message m;
    if (!PostMessageW(wide,registered,TAG,7) || !PeekMessageA(&m,wide,registered,registered,0) ||
        m.id!=registered || m.w!=TAG || m.l!=7 || GetMessageA(&m,0,0,0)!=1 ||
        DispatchMessageA(&m)!=TAG+7) return 20;
    if (!PostMessageA(ansi,registered,TAG,11) || GetMessageW(&m,ansi,registered,registered)!=1 ||
        DispatchMessageW(&m)!=TAG+11) return 21;

    if (!SetWindowTextA(edit,"")) return 22;
    static const u16 chars[]={0x3a9,0xd83d,0xde00};
    for (unsigned i=0;i<3;i++) {
        SendMessageW(ansi,0x102,chars[i],1);
        if (!PostMessageW(edit,0x102,chars[i],1)) return 23;
    }
    if (received_count!=sizeof(encoded)) return 24;
    for (unsigned i=0;i<sizeof(encoded);i++) {
        if (received[i]!=encoded[i] || !PeekMessageA(&m,edit,0x102,0x102,0) ||
            m.w!=encoded[i] || !PeekMessageA(&m,edit,0x102,0x102,1) || m.w!=encoded[i])
            return 25;
        DispatchMessageA(&m);
    }
    if (GetWindowTextW(edit,units,64)!=3 || !same_w(units,W("Ω\U0001f600"))) return 26;
    if (!SetWindowTextW(edit,W(""))) return 27;
    for (unsigned i=0;i<sizeof(encoded);i++) {
        if (!PostMessageA(edit,0x102,encoded[i],1)) return 28;
        SendMessageA(edit,0x102,encoded[i],1);
    }
    for (unsigned i=0;i<3;i++) {
        if (GetMessageW(&m,edit,0x102,0x102)!=1 || m.w!=chars[i]) return 29;
        DispatchMessageW(&m);
    }
    if (GetWindowTextA(edit,bytes,64)!=12 || !same_a(bytes,"Ω\U0001f600Ω\U0001f600")) return 30;
    // A caller posting one byte at a time can inspect each byte before
    // posting the next. A translation buffer must not hide a lone lead byte.
    if (!SetWindowTextW(edit,W(""))) return 34;
    for (unsigned i=0;i<sizeof(encoded);i++) {
        if (!PostMessageA(edit,0x102,encoded[i],1) || !PeekMessageA(&m,edit,0x102,0x102,0) ||
            m.w!=encoded[i] || GetMessageA(&m,edit,0x102,0x102)!=1 || m.w!=encoded[i]) return 35;
        DispatchMessageA(&m);
    }
    if (GetWindowTextW(edit,units,64)!=3 || !same_w(units,W("Ω\U0001f600"))) return 36;
    // UTF-8 conversion with no strict flags replaces invalid input. A
    // continuation outside E0's allowed range starts a new malformed part.
    if (!SetWindowTextA(ansi,"\xe0\x80" "B") || GetWindowTextW(ansi,units,64)!=3 ||
        !same_w(units,W("\ufffd\ufffdB"))) return 37;
    // The same holds for class names, menus and the text of controls: one byte
    // of a legacy code page must not end the process.
    cls.proc=ansi_proc; cls.class_name="Caf\xe9";
    if (!RegisterClassA(&cls)) return 40;
    handle legacy=CreateWindowExA(0,"Caf\xe9","",0,0,0,210,90,0,0,self,0);
    if (GetClassNameW(legacy,units,64)!=4 || !same_w(units,W("Caf\ufffd")) || !DestroyWindow(legacy) ||
        !UnregisterClassA("Caf\xe9",self)) return 41;
    handle menu=CreatePopupMenu();
    if (!AppendMenuA(menu,0,5,"\xd6" "ffnen") || GetMenuStringW(menu,5,units,64,0)!=6 ||
        !same_w(units,W("\ufffd" "ffnen")) || !DestroyMenu(menu)) return 42;
    // A window can be subclassed with a procedure using a different
    // encoding. CallWindowProcA must bridge back to the original WNDPROC.
    saved=SetWindowLongPtrA(wide,-4,(u64)ansi_subclass);
    if (!saved || !SetWindowTextW(wide,W("wrapped-λ")) || wrapped!=1 || failed ||
        GetWindowTextW(wide,units,64)!=9 || !same_w(units,W("wrapped-λ"))) return 38;
    if (SetWindowLongPtrA(wide,-4,saved)!=(u64)ansi_subclass ||
        !SetWindowTextA(wide,"restored-Ω") || GetWindowTextW(wide,units,64)!=10 ||
        !same_w(units,W("restored-Ω"))) return 39;
    PostQuitMessage(71);
    if (GetMessageA(&m,0,0,0)!=0 || m.id!=18 || m.w!=71) return 31;
    if (failed || !DestroyWindow(wide) || !DestroyWindow(ansi) ||
        !UnregisterClassW(W("Wide-雪"),self) || !UnregisterClassA("Ansi-π",self)) return 32;
    return PRINT("GUI ANSI and Unicode messaging OK\n") ? 0 : 33;
}
