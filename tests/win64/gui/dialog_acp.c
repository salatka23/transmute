#include "api.h"

typedef u64 (*dlgproc)(handle,u32,u64,u64);
typedef struct { handle window; u32 id; u64 w,l; u32 time; int x,y; u32 reserved; } message;
IMPORT handle CreateDialogParamA(handle,const char*,handle,dlgproc,u64);
IMPORT handle CreateDialogIndirectParamA(handle,const void*,handle,dlgproc,u64);
IMPORT u64 DialogBoxParamA(handle,const char*,handle,dlgproc,u64);
IMPORT u64 DialogBoxIndirectParamA(handle,const void*,handle,dlgproc,u64);
IMPORT int EndDialog(handle,u64);
IMPORT int DestroyWindow(handle);
IMPORT int IsWindow(handle);
IMPORT int IsWindowEnabled(handle);
IMPORT int EnableWindow(handle,int);
IMPORT handle GetDlgItem(handle,int);
IMPORT handle GetFocus(void);
IMPORT handle GetNextDlgTabItem(handle,handle,int);
IMPORT u64 GetWindowLongPtrA(handle,int);
IMPORT u64 SetWindowLongPtrA(handle,int,u64);
IMPORT u64 SetWindowLongPtrW(handle,int,u64);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT u64 SendMessageA(handle,u32,u64,u64);
IMPORT u64 SendDlgItemMessageA(handle,int,u32,u64,u64);
IMPORT int IsDialogMessageA(handle,message*);
IMPORT int IsDialogMessageW(handle,message*);
IMPORT u64 DefDlgProcA(handle,u32,u64,u64);
IMPORT u64 DefDlgProcW(handle,u32,u64,u64);
IMPORT int GetWindowTextW(handle,u16*,int);
IMPORT int GetWindowTextA(handle,char*,int);
IMPORT int GetWindowTextLengthW(handle);
IMPORT int GetWindowTextLengthA(handle);
IMPORT int SetWindowTextW(handle,const u16*);
IMPORT int SetWindowTextA(handle,const char*);
IMPORT int PostMessageA(handle,u32,u64,u64);
IMPORT int GetDlgItemTextA(handle,int,char*,int);
IMPORT int GetDlgItemTextW(handle,int,u16*,int);
#define NAME "PANEL\xce\xa9"
#define VALUE "A\xce\xa9\xe8\xa1\xa8"
#define ID(n) ((const char*)(u64)(n))
#define DEF(n) (0x534b0000u|(n))
#define MODAL 0x1234567887654321ull
static _Alignas(4) const u16 minimal[]={0,0x8000,0,0,0,4,5,50,25,0,0,0x8868,0x3a9,0};
static int initialized,errors,commands,nested,ansi_text,wide_text,override_text;
static char bytes[32];
static u16 text[32];

static int matches(const char* x,const char* y) {
    for (;*x && *x==*y;++x,++y) {}
    return *x==*y;
}

static u64 wide_proc(handle h,u32 id,u64 w,u64 l) {
    (void)h; (void)w;
    if (id==12) {
        const u16* p=(const u16*)l;
        if (!p || p[0]!='A' || p[1]!=0x3a9 || p[2]!=0x8868 || p[3]) errors|=1;
        ++wide_text;
    }
    return 0;
}

static u64 ansi_proc(handle h,u32 id,u64 w,u64 l) {
    if (id==0x110) {
        ++initialized;
        SetWindowLongPtrA(h,16,l);
        if (l==1 || l==2) {
            if (w || GetWindowTextA(h,bytes,32)!=5 || (u8)bytes[0]!=0xe8 || (u8)bytes[3]!=0xce)
                errors|=2;
            if (l==2 && !EndDialog(h,MODAL)) errors|=4;
            return 0;
        }
        if (!w || (handle)w!=GetDlgItem(h,102) || GetDlgItemTextA(h,102,bytes,32)!=6 ||
            !matches(bytes,VALUE) || GetWindowLongPtrA(h,8)!=(u64)ansi_proc) errors|=8;
        if (l==3 && !PostMessageA((handle)w,0x100,13,1)) errors|=16;
        return 1;
    }
    if (id==12) {
        if (!matches((const char*)l,VALUE) || SendMessageW(h,0x8101,7,9)!=MODAL) errors|=32;
        ++ansi_text;
        return 0; // Default processing still writes the Unicode dialog title.
    }
    if (id==0x8101) {
        if (w!=7 || l!=9) errors|=64;
        ++nested;
        SetWindowLongPtrA(h,0,MODAL);
        return 1;
    }
    if (override_text && (id==13 || id==14)) {
        if (id==13) {
            if (!l || w<4) { errors|=128; return 0; }
            char* p=(char*)l;
            p[0]='X'; p[1]=(char)0xce; p[2]=(char)0xa9; p[3]=0;
        }
        SetWindowLongPtrA(h,0,3);
        return 1;
    }
    if (id==0x111 && !((u32)w>>16)) {
        if ((w!=2 && w!=103) || GetDlgItem(h,(int)w)!=(handle)l) errors|=256;
        ++commands;
        if (GetWindowLongPtrA(h,16)==3 && !EndDialog(h,MODAL+w)) errors|=512;
        return 1;
    }
    return 0;
}

int entry(void) {
    handle self=GetModuleHandleW(0);
    if (CreateDialogParamA(self,"Absent",0,ansi_proc,0) || CreateDialogParamA(self,ID(19),0,ansi_proc,0) ||
        initialized) return 1;
    handle h=CreateDialogParamA(self,NAME,0,ansi_proc,MODAL);
    if (!h || errors || initialized!=1 || GetWindowLongPtrA(h,16)!=MODAL) return 2;
    handle edit=GetDlgItem(h,102),save=GetDlgItem(h,103),cancel=GetDlgItem(h,2);
    if (!edit || GetFocus()!=edit || GetWindowTextA(h,bytes,32)!=9 ||
        !matches(bytes,"Dialog \xce\xa9") || GetWindowTextW(h,text,32)!=8 || text[7]!=0x3a9) return 3;
    if (!SetWindowTextW(h,W("AΩ表")) || !SetWindowTextA(h,VALUE) || ansi_text!=2 || nested!=2 ||
        GetWindowTextA(h,bytes,32)!=6 || !matches(bytes,VALUE) || errors) return 4;
    override_text=1;
    if (GetWindowTextLengthW(h)!=2 || GetWindowTextLengthA(h)!=3 ||
        GetWindowTextW(h,text,32)!=2 || text[0]!='X' || text[1]!=0x3a9 || text[2] ||
        GetWindowTextA(h,bytes,32)!=3 || !matches(bytes,"X\xce\xa9") || errors) return 5;
    override_text=0;
    // Through the other API a procedure is a handle that restores it with its encoding.
    const u64 old=SetWindowLongPtrW(h,8,(u64)wide_proc);
    if (old>>16!=0xffff || !SetWindowTextA(h,VALUE) || wide_text!=1 ||
        SetWindowLongPtrW(h,8,old)!=(u64)wide_proc || GetWindowLongPtrA(h,8)!=(u64)ansi_proc || errors) return 6;
    if (SendMessageA(h,0x400,0,0)!=DEF(103) || DefDlgProcW(h,0x400,0,0)!=DEF(103) ||
        !DefDlgProcA(h,0x401,2,0) || SendMessageW(h,0x400,0,0)!=DEF(2) ||
        !SendMessageW(h,0x401,103,0)) return 7;
    if (GetNextDlgTabItem(h,0,0) || GetNextDlgTabItem(h,edit,1)!=cancel ||
        GetNextDlgTabItem(h,edit,0)!=save) return 8;
    message key={edit,0x100,9,1,0,0,0,0};
    if (!IsDialogMessageA(h,&key) || GetFocus()!=save) return 9;
    SendMessageA(h,0x28,(u64)edit,1); // WM_NEXTDLGCTL also selects the edit's text.
    if (GetFocus()!=edit || SendDlgItemMessageA(h,102,0xb0,0,0)!=0x30000) return 10;
    key.id=0x102; key.w=0xce;
    if (!IsDialogMessageA(h,&key)) return 11;
    key.w=0xa9;
    if (!IsDialogMessageA(h,&key) || GetDlgItemTextW(h,102,text,32)!=1 ||
        text[0]!=0x3a9 || text[1]) return 12;
    key.id=0x100; key.w=13;
    EnableWindow(save,0);
    if (!IsDialogMessageW(h,&key) || commands) return 13;
    EnableWindow(save,1);
    if (!IsDialogMessageA(h,&key) || commands!=1) return 14;
    key.w=27;
    if (!IsDialogMessageW(h,&key) || commands!=2 || errors) return 15;
    if (DialogBoxParamA(self,ID(18),h,ansi_proc,3)!=MODAL+103 ||
        !IsWindowEnabled(h) || commands!=3 || initialized!=2 || errors) return 16;
    // Alt+S invokes the unique push button. Alt+N moves the focus from
    // the button to the tab stop following the static '&Name' label.
    key.id=0x106; key.w='s';
    if (!IsDialogMessageW(h,&key) || commands!=4 || errors) return 20;
    key.window=save; key.w='N';
    if (!IsDialogMessageA(h,&key) || GetFocus()!=edit || commands!=4) return 21;
    if (!SetWindowTextW(save,W("&&Skip"))) return 22;
    key.window=edit; key.w='s';
    (void)IsDialogMessageW(h,&key);
    if (commands!=4 || errors) return 23;
    if (!DestroyWindow(h) || IsWindow(h)) return 17;
    h=CreateDialogIndirectParamA(self,minimal,0,ansi_proc,1);
    if (!h || !DestroyWindow(h) || DialogBoxIndirectParamA(self,minimal,0,ansi_proc,2)!=MODAL ||
        initialized!=4 || errors) return 18;
    return PRINT("GUI ANSI dialogs OK\n") ? 0 : 19;
}
