#include "api.h"

typedef u64 (*dlgproc)(handle,u32,u64,u64);
IMPORT handle CreateDialogIndirectParamW(handle,const void*,handle,dlgproc,u64);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT handle GetDlgItem(handle,int);
typedef struct { handle window; u32 id; u64 w,l; u32 time; int x,y; u32 reserved; } message;
IMPORT int IsDialogMessageW(handle,message*);
IMPORT handle GetNextDlgGroupItem(handle,handle,int);
IMPORT handle GetNextDlgTabItem(handle,handle,int);
IMPORT int CheckDlgButton(handle,int,u32);
IMPORT int CheckRadioButton(handle,int,int,int);
IMPORT u32 IsDlgButtonChecked(handle,int);
IMPORT u32 GetDlgItemInt(handle,int,int*,int);
IMPORT int SetDlgItemInt(handle,int,u32,int);
IMPORT int SetDlgItemTextW(handle,int,const u16*);
IMPORT int GetDlgItemTextW(handle,int,u16*,int);
IMPORT u64 SendDlgItemMessageW(handle,int,u32,u64,u64);
IMPORT u64 SendDlgItemMessageA(handle,int,u32,u64,u64);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT u32 GetWindowLongW(handle,int);
IMPORT handle SetFocus(handle);
IMPORT handle GetFocus(void);
IMPORT handle GetCapture(void);
IMPORT int ReleaseCapture(void);
IMPORT int EnableWindow(handle,int);

enum { CHECK=0xf0, SETCHECK, STATE, SETSTATE, STYLE, CLICK, GROUP=0x20000, TAB=0x10000 };
static _Alignas(4) const u16 minimal[]={0,0x9000,0,0,0,1,2,160,150,0,0,0};
static u32 clicks,latest,observed;
static u64 proc(handle dialog,u32 msg,u64 w,u64 l) {
    if (msg==0x111 && !(w>>16) && l && GetDlgItem(dialog,(int)w)==(handle)l) {
        ++clicks;
        latest=(u32)w;
        observed=IsDlgButtonChecked(dialog,latest);
        return 1;
    }
    return 0;
}

static handle add(handle dialog,u32 id,u32 style,int y) {
    return CreateWindowExW(0,W("BUTTON"),W("Option"),0x50000000|style,4,y,115,20,
                           dialog,(handle)(u64)id,0,0);
}

static int number(handle h,const u16* text,int sign,u32 expected,int valid) {
    int ok=123;
    return SetDlgItemTextW(h,11,text) &&
           GetDlgItemInt(h,11,&ok,sign)==expected && ok==valid &&
           GetDlgItemInt(h,11,0,sign)==expected;
}

typedef struct { u32 mask,pad; u64 glyph; u32 style; int width,height,pad2; } split_info;
typedef struct { int width,height; } extent;

// Split buttons, command links and ideal sizes. Returns the line that failed.
static u32 version6(handle h) {
    handle split=add(h,30,12,60),link=add(h,31,14,60),plain=add(h,32,0,60);
    split_info info={15,0,0,0,0,0,0};
    if (!SendMessageW(split,0x1608,0,(u64)&info) || info.style!=2 || info.width<=0 || info.height) return __LINE__;
    const int usual=info.width;
    info.mask=8; info.width=40; info.height=7;
    if (!SendMessageW(split,0x1607,0,(u64)&info)) return __LINE__;
    info.width=0;
    if (!SendMessageW(split,0x1608,0,(u64)&info) || info.width!=40 || info.height!=7) return __LINE__;
    info.width=-3; // back to the glyph's own width
    SendMessageW(split,0x1607,0,(u64)&info);
    if (!SendMessageW(split,0x1608,0,(u64)&info) || info.width!=usual) return __LINE__;

    u16 note[8]={'x',0};
    u32 room=8;
    if (SendMessageW(link,0x160a,(u64)&room,(u64)note) || note[0]!='x' || room!=8) return __LINE__; // none yet
    if (!SendMessageW(link,0x1609,0,(u64)W("note")) || SendMessageW(link,0x160b,0,0)!=4 ||
        !SendMessageW(link,0x160a,(u64)&room,(u64)note) || note[3]!='e' || note[4]) return __LINE__;
    room=4; // too short: what fits, and the size needed
    if (SendMessageW(link,0x160a,(u64)&room,(u64)note) || room!=5 || note[2]!='t' || note[3]) return __LINE__;
    if (SendMessageW(plain,0x1609,0,(u64)W("note"))) return __LINE__;

    extent size={0,0},wide={1000,0};
    if (!SendMessageW(plain,0x1601,0,(u64)&size) || size.width<=0 || size.width>=115 || size.height<=0) return __LINE__;
    if (!SendMessageW(link,0x1601,0,(u64)&wide) || wide.width<=0 || wide.width>=1000) return __LINE__;
    size.width=13;
    if (!SendMessageW(link,0x1601,0,(u64)&size) || size.width!=13 || size.height<=0) return __LINE__; // stays within
    SendMessageW(plain,12,0,(u64)W(""));
    size.width=0;
    if (!SendMessageW(plain,0x1601,0,(u64)&size) || size.width!=115 || size.height!=20) return __LINE__; // nothing to show
    DestroyWindow(split); DestroyWindow(link); DestroyWindow(plain);
    return 0;
}

u32 entry(void) {
    handle h=CreateDialogIndirectParamW(GetModuleHandleW(0),minimal,0,proc,0);
    handle manual=add(h,10,2,0),automatic=add(h,12,3,20),tri=add(h,13,6,40);
    handle p=add(h,14,0,60);
    handle edit=CreateWindowExW(0,W("EDIT"),W("0"),0x50000000,120,0,100,20,h,(handle)11,0,0);
    if (!h || !manual || !automatic || !tri || !p || !edit) return 1;
    if (!CheckDlgButton(h,10,1) || IsDlgButtonChecked(h,10)!=1 ||
        SendDlgItemMessageW(h,10,CHECK,0,0)!=1 || SendDlgItemMessageA(h,10,CHECK,0,0)!=1 ||
        !CheckDlgButton(h,13,2) || IsDlgButtonChecked(h,13)!=2 || clicks) return 2;
    SendMessageW(p,SETCHECK,1,0);
    if (IsDlgButtonChecked(h,14) || CheckDlgButton(h,999,1) || IsDlgButtonChecked(h,999)) return 3;
    SendMessageW(manual,CLICK,0,0);
    if (clicks!=1 || latest!=10 || observed!=1 || !IsDlgButtonChecked(h,10)) return 4;
    SendMessageW(automatic,CLICK,0,0);
    if (clicks!=2 || latest!=12 || observed!=1) return 5;
    for (u32 n=0;n<3;++n) {
        SendMessageW(tri,CLICK,0,0);
        if (latest!=13 || observed!=n || IsDlgButtonChecked(h,13)!=n) return 6;
    }
    if (clicks!=5) return 7;
    SetFocus(manual);
    SendMessageW(manual,SETSTATE,1,0);
    if ((SendMessageW(manual,STATE,0,0)&15)!=13 || SendMessageW(manual,CHECK,0,0)!=1) return 8;
    SendMessageW(manual,SETSTATE,0,0);
    if ((SendMessageW(manual,STATE,0,0)&15)!=9) return 9;
    SendMessageW(automatic,0x201,1,0x00010001);
    if (GetFocus()!=automatic || GetCapture()!=automatic || !(SendMessageW(automatic,STATE,0,0)&4) ||
        !ReleaseCapture() || (SendMessageW(automatic,STATE,0,0)&4)) return 10;
    SendMessageW(automatic,0x202,0,0x00010001);
    if (clicks!=5) return 11;
    SendMessageW(automatic,0x100,32,1);
    if (!(SendMessageW(automatic,STATE,0,0)&4)) return 12;
    SendMessageW(automatic,0x101,32,1);
    if (clicks!=6 || latest!=12 || observed || (SendMessageW(automatic,STATE,0,0)&4)) return 13;
    EnableWindow(automatic,0);
    SendMessageW(automatic,CLICK,0,0);
    if (clicks!=6 || IsDlgButtonChecked(h,12)) return 14;
    SendMessageW(p,STYLE,1,1);
    if ((SendMessageW(p,0x87,0,0)&0x2030)!=0x2010 || (GetWindowLongW(p,-16)&15)!=1) return 15;
    // IDs and creation order intentionally disagree. CheckRadioButton uses
    // the ID interval. Auto-radio clicks instead honor WS_GROUP boundaries.
    handle a=add(h,101,GROUP|TAB|9,80),b=add(h,120,9,100),c=add(h,103,9,120);
    handle d=add(h,102,GROUP|TAB|9,140),e=add(h,104,9,160);
    if (!a || !b || !c || !d || !e || !CheckDlgButton(h,120,1) ||
        !CheckDlgButton(h,102,1) || !CheckRadioButton(h,101,103,103) ||
        IsDlgButtonChecked(h,101) || IsDlgButtonChecked(h,102) || !IsDlgButtonChecked(h,103) ||
        !IsDlgButtonChecked(h,120) || clicks!=6) return 16;
    SendMessageW(d,CLICK,0,0);
    SendMessageW(a,CLICK,0,0);
    if (clicks!=8 || latest!=101 || observed!=1 || !IsDlgButtonChecked(h,102) ||
        IsDlgButtonChecked(h,103) || IsDlgButtonChecked(h,120) ||
        !(GetWindowLongW(a,-16)&TAB) || (GetWindowLongW(c,-16)&TAB)) return 17;
    SendMessageW(c,CLICK,0,0);
    if (clicks!=9 || latest!=103 || observed!=1 || !IsDlgButtonChecked(h,102) ||
        IsDlgButtonChecked(h,101) || (GetWindowLongW(a,-16)&TAB) || !(GetWindowLongW(c,-16)&TAB))
        return 18;
    if (GetNextDlgGroupItem(h,c,0)!=a || GetNextDlgGroupItem(h,a,1)!=c ||
        GetNextDlgTabItem(h,c,0)!=d || GetNextDlgTabItem(h,d,1)!=c) return 23;
    EnableWindow(b,0);
    if (GetNextDlgGroupItem(h,a,0)!=c || GetNextDlgGroupItem(h,c,1)!=a) return 24;
    message right={c,0x100,39,1,0,0,0,0};
    // An unchecked radio button reports a click when it gets the focus, and the arrow then clicks it.
    if (!IsDialogMessageW(h,&right) || GetFocus()!=a || clicks!=11 || latest!=101 ||
        !IsDlgButtonChecked(h,101) || IsDlgButtonChecked(h,103) || GetNextDlgTabItem(h,d,1)!=a) return 25;
    if (version6(h)) return 27;
    char ansi[8]={0};
    if (!SendDlgItemMessageA(h,11,12,0,(u64)"aΩz") ||
        SendDlgItemMessageA(h,11,14,0,0)!=4 || SendDlgItemMessageA(h,11,13,3,(u64)ansi)!=1 ||
        ansi[0]!='a' || ansi[1] || SendDlgItemMessageA(h,11,13,8,(u64)ansi)!=4 ||
        ansi[3]!='z' || ansi[4]) return 26;
    int ok=0;
    u16 text[16];
    if (!SetDlgItemInt(h,11,0xffffffff,0) || GetDlgItemTextW(h,11,text,16)!=10 ||
        text[0]!='4' || text[9]!='5' || GetDlgItemInt(h,11,&ok,0)!=0xffffffff || !ok ||
        !SetDlgItemInt(h,11,0x80000000,1) || GetDlgItemTextW(h,11,text,16)!=11 ||
        text[0]!='-' || text[10]!='8' || GetDlgItemInt(h,11,&ok,1)!=0x80000000 || !ok) return 19;
    if (!number(h,W("  0000x"),1,0,1) || !number(h,W(" -2147483648x"),1,0x80000000,1) ||
        !number(h,W("2147483648"),1,0,0) || !number(h,W("-2147483649"),1,0,0) ||
        !number(h,W("4294967296"),0,0,0) || !number(h,W("-1"),0,0,0) ||
        !number(h,W(" +37 bits"),0,37,1) || !number(h,W("+-5"),1,0,0) ||
        !number(h,W("   "),0,0,0) || !number(h,W("42Ω"),0,42,1)) return 20;
    ok=1;
    if (GetDlgItemInt(h,999,&ok,0) || ok || SetDlgItemInt(h,999,2,0) ||
        !DestroyWindow(h) || CheckDlgButton(h,10,1)) return 21;
    return PRINT("GUI dialog buttons and integers OK\n") ? 0 : 22;
}
