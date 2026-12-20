#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style;
    wndproc proc;
    int class_extra, window_extra;
    handle instance, icon, cursor, background;
    const u16 *menu_name, *class_name;
} window_class;
typedef struct { u8 flags,pad; u16 key,command; } accel;
typedef struct { handle window; u32 id; u64 w,l; u32 time; int x,y; u32 tail; } message;
_Static_assert(sizeof(message)==48 && sizeof(accel)==6,"Win64 MSG and ACCEL");
IMPORT u16 RegisterClassW(const window_class*);
IMPORT int UnregisterClassW(const u16*,handle);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT int EnableWindow(handle,int);
IMPORT handle SetCapture(handle);
IMPORT int ReleaseCapture(void);
IMPORT handle CreateMenu(void);
IMPORT handle CreatePopupMenu(void);
IMPORT int AppendMenuW(handle,u32,u64,const u16*);
IMPORT int EnableMenuItem(handle,u32,u32);
IMPORT int SetMenu(handle,handle);
IMPORT int IsMenu(handle);
IMPORT handle GetSystemMenu(handle,int);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT handle LoadAcceleratorsW(handle,const u16*);
IMPORT handle LoadAcceleratorsA(handle,const char*);
IMPORT handle CreateAcceleratorTableW(const accel*,int);
IMPORT handle CreateAcceleratorTableA(const accel*,int);
IMPORT int DestroyAcceleratorTable(handle);
IMPORT int CopyAcceleratorTableW(handle,accel*,int);
IMPORT int CopyAcceleratorTableA(handle,accel*,int);
IMPORT int TranslateAcceleratorW(handle,handle,const message*);
IMPORT int TranslateAcceleratorA(handle,handle,const message*);
IMPORT int GetKeyboardState(u8*);
IMPORT int SetKeyboardState(const u8*);
#define ID(n) ((const u16*)(u64)(n))

static window_class cls;
static accel buffer[8],dynamic={1,0,'K',610};
static message msg;
static u8 keys[256],readback[256];
static handle frame,menu,popup,system_menu;
static int commands,systems,initial,popups,deny,fail;
static u64 last;
static u64 proc(handle h,u32 id,u64 w,u64 l) {
    if (id==0x111 || id==0x112) {
        if (w>>16!=1 || (id==0x111 && l)) fail=1;
        if (id==0x111) ++commands;
        else ++systems;
        last=w&0xffff;
        return 0;
    }
    if (id==0x116) { // WM_INITMENU
        if ((handle)w!=menu && (handle)w!=system_menu) fail=2;
        ++initial;
    }
    if (id==0x117 && (handle)w==popup) {
        ++popups;
        if (deny) { deny=0; EnableMenuItem(popup,501,1); }
    }
    return DefWindowProcW(h,id,w,l);
}
static int translate(handle table,u32 message_id,u32 key,u32 modifiers) {
    keys[16]=(modifiers&4) ? 128 : 0;
    keys[17]=(modifiers&8) ? 128 : 0;
    keys[18]=(modifiers&16) ? 128 : 0;
    if (!SetKeyboardState(keys) || !GetKeyboardState(readback) ||
        keys[16]!=readback[16] || keys[17]!=readback[17] || keys[18]!=readback[18]) fail=3;
    msg.id=message_id; msg.w=key; msg.l=modifiers&16 ? 0x20000001 : 1;
    return TranslateAcceleratorW(frame,table,&msg);
}

int entry(u64 batch) {
    handle self=GetModuleHandleW(0);
    cls.proc=proc; cls.instance=self; cls.class_name=W("ShortcutParent");
    if (!RegisterClassW(&cls)) return 1;
    frame=CreateWindowExW(0,cls.class_name,0,0x00cf0000,0,0,320,160,0,0,self,0);
    if (!frame) return 2;
    msg.window=frame;
    handle table=LoadAcceleratorsW(self,ID(51));
    if (!table || CopyAcceleratorTableW(table,0,0)!=6) return 3;
    buffer[2].key=0xffff;
    if (CopyAcceleratorTableA(table,buffer,2)!=2 || buffer[0].flags!=9 || buffer[0].key!='S' ||
        buffer[0].command!=501 || buffer[1].flags!=13 || buffer[2].key!=0xffff) return 4;
    if (CopyAcceleratorTableW(table,buffer,8)!=6 || buffer[5].flags!=5 ||
        buffer[5].key!=0x71 || buffer[5].command!=777) return 5;
    handle same=LoadAcceleratorsA(self,(const char*)51);
    if (same!=table || DestroyAcceleratorTable(same) || CopyAcceleratorTableW(table,0,0)!=6)
        return 6;
    if (LoadAcceleratorsW(self,ID(52)) || LoadAcceleratorsW(self,ID(53)) ||
        LoadAcceleratorsW(self,ID(54)) || LoadAcceleratorsW(self,ID(99))) return 7;
    handle named=LoadAcceleratorsA(self,"Editing");
    if (!named || CopyAcceleratorTableW(named,buffer,1)!=1 || buffer[0].command!=601) return 8;
    menu=CreateMenu(); popup=CreatePopupMenu();
    if (!menu || !popup || !AppendMenuW(popup,0,501,W("Save")) ||
        !AppendMenuW(menu,16,(u64)popup,W("File")) || !SetMenu(frame,menu)) return 9;
    if (translate(table,0x100,'S',0) || translate(table,0x101,'S',8) ||
        translate(table,0x100,'S',4) || commands || fail) return 10;
    if (!translate(table,0x100,'S',8) || last!=501 || commands!=1 ||
        initial!=1 || popups!=1 || fail) return 11;
    deny=1;
    if (!translate(table,0x100,'S',8) || commands!=1 || deny || popups!=2) return 12;
    EnableMenuItem(popup,501,0);
    SetCapture(frame);
    translate(table,0x100,'S',8);
    if (commands!=1 || popups!=2 || !ReleaseCapture()) return 13;
    EnableWindow(frame,0);
    translate(table,0x100,'S',8);
    if (commands!=1 || popups!=2) return 14;
    EnableWindow(frame,1);
    if (!translate(table,0x100,'S',12) || last!=502 || commands!=2 ||
        !translate(table,0x104,'X',16) || last!=503 || commands!=3 ||
        !translate(table,0x102,'q',0) || last!=504 || commands!=4 || fail) return 15;
    system_menu=GetSystemMenu(frame,0);
    if (!system_menu || !IsMenu(system_menu) || !AppendMenuW(system_menu,0,777,W("Extra")) ||
        !translate(table,0x100,0x70,0) || systems!=1 || last!=0xf060 ||
        !translate(table,0x100,0x71,4) || systems!=2 || last!=777 || fail) return 16;
    if (GetSystemMenu(frame,1) || IsMenu(system_menu)) return 17;
    system_menu=GetSystemMenu(frame,0);
    if (!system_menu || !translate(table,0x100,0x71,4) || commands!=5 ||
        systems!=2 || last!=777 || fail) return 18;
    if (CreateAcceleratorTableW(&dynamic,0) || CreateAcceleratorTableA(&dynamic,32768)) return 19;
    handle own=CreateAcceleratorTableA(&dynamic,1);
    dynamic.key='Q';
    if (!own || !translate(own,0x100,'K',0) || last!=610 || commands!=6) return 20;
    msg.w='N';
    u32 n=batch && batch<=4096 ? (u32)batch : 1;
    for (u32 i=0;i<n;++i)
        if (!TranslateAcceleratorA(frame,named,&msg) || last!=601 || fail) return 21;
    if (commands!=6+(int)n || !DestroyAcceleratorTable(own) || DestroyAcceleratorTable(own) ||
        CopyAcceleratorTableW(own,0,0) || !DestroyAcceleratorTable(table) ||
        !DestroyAcceleratorTable(named) || TranslateAcceleratorA(frame,named,&msg)) return 22;
    if (!DestroyWindow(frame) || IsMenu(system_menu) || IsMenu(menu) ||
        !UnregisterClassW(cls.class_name,self) || fail) return 23;
    return PRINT("GUI accelerator tables OK\n") ? 0 : 24;
}
