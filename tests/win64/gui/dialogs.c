#include "api.h"

typedef u64 (*dlgproc)(handle,u32,u64,u64);
typedef struct { int left,top,right,bottom; } rect;
typedef struct { handle window; u32 id; u64 w,l; u32 time; int x,y; u32 reserved; } message;
IMPORT handle CreateDialogParamW(handle,const u16*,handle,dlgproc,u64);
IMPORT handle CreateDialogIndirectParamW(handle,const void*,handle,dlgproc,u64);
IMPORT u64 DialogBoxParamW(handle,const u16*,handle,dlgproc,u64);
IMPORT u64 DialogBoxIndirectParamW(handle,const void*,handle,dlgproc,u64);
IMPORT int EndDialog(handle,u64);
IMPORT int DestroyWindow(handle);
IMPORT int IsWindow(handle);
IMPORT handle GetDlgItem(handle,int);
IMPORT int GetDlgItemTextW(handle,int,u16*,int);
IMPORT int GetDlgItemTextA(handle,int,char*,int);
IMPORT int SetDlgItemTextW(handle,int,const u16*);
IMPORT int SetDlgItemTextA(handle,int,const char*);
IMPORT u32 GetDlgItemInt(handle,int,int*,int);
IMPORT int SetDlgItemInt(handle,int,u32,int);
IMPORT u64 SendDlgItemMessageW(handle,int,u32,u64,u64);
IMPORT u64 GetWindowLongPtrW(handle,int);
IMPORT u64 SetWindowLongPtrW(handle,int,u64);
IMPORT int GetWindowTextW(handle,u16*,int);
IMPORT handle GetFocus(void);
IMPORT int PostMessageW(handle,u32,u64,u64);
IMPORT int IsDialogMessageW(handle,message*);
IMPORT u32 GetDialogBaseUnits(void);
IMPORT int MapDialogRect(handle,rect*);
#define ID(n) ((const u16*)(u64)(n))

// DWORD-aligned, standard, no items or font. Menu and class use defaults.
static _Alignas(4) const u16 minimal[] = {0,0x8000,0,0,0,4,5,50,25,0,0,'O','K',0};
static int initializations,commands,failures;
static u16 text[50];
static char bytes[16];

static u64 proc(handle h,u32 id,u64 w,u64 l) {
    if (id == 0x110) {
        ++initializations;
        SetWindowLongPtrW(h,16,l);
        if (l == 99) {
            if (!EndDialog(h,0x1234567887654321ull) || !IsWindow(h)) ++failures;
            return 0;
        }
        if (l == 77) return 0;
        if ((handle)w != GetDlgItem(h,102) || !w || !GetDlgItem(h,101) || !GetDlgItem(h,103) ||
            GetDlgItemTextW(h,101,text,50) != 6 || text[5] != 0x03a9 ||
            !SendDlgItemMessageW(h,102,0x31,0,0)) ++failures;
        if (l == 55 && !PostMessageW(h,0x111,103,(u64)GetDlgItem(h,103))) ++failures;
        return 1;
    }
    if (id == 0x111 && w == 103 && (handle)l == GetDlgItem(h,103)) {
        ++commands;
        if (GetWindowLongPtrW(h,16) == 55 && !EndDialog(h,987)) ++failures;
        return 1;
    }
    return 0;
}

int entry(void) {
    handle self = GetModuleHandleW(0);
    if (CreateDialogParamW(self,ID(9),0,proc,1) || CreateDialogParamW(self,ID(10),0,proc,1) ||
        CreateDialogParamW(self,ID(11),0,proc,1) || initializations) return 1;
    handle h = CreateDialogParamW(self,ID(8),0,proc,0xabc00000001ull);
    if (!h || failures || initializations != 1 || GetWindowLongPtrW(h,16) != 0xabc00000001ull ||
        GetWindowTextW(h,text,50) != 8 || text[7] != 0x03a9 || GetFocus() != GetDlgItem(h,102)) return 2;
    if (!SetDlgItemTextW(h,102,W("Hello Ω")) || GetDlgItemTextW(h,102,text,50) != 7 ||
        text[6] != 0x03a9 || text[7] || !SetDlgItemTextA(h,102,"data") ||
        GetDlgItemTextA(h,102,bytes,16) != 4 || bytes[3]!='a' || bytes[4]) return 3;
    int ok=0;
    if (!SetDlgItemInt(h,102,(u32)-123,1) || (int)GetDlgItemInt(h,102,&ok,1) != -123 || !ok ||
        !SetDlgItemTextW(h,102,W("bad")) || GetDlgItemInt(h,102,&ok,1) || ok) return 4;
    SendDlgItemMessageW(h,103,0xf5,0,0);
    if (commands != 1) return 5;
    message key = {GetDlgItem(h,102),0x100,9,1,0,0,0,0};
    if (!IsDialogMessageW(h,&key) || GetFocus() != GetDlgItem(h,103)) return 6;
    if (!DestroyWindow(h) || IsWindow(h) || failures) return 7;
    h = CreateDialogIndirectParamW(self,minimal,0,proc,77);
    rect r = {0,0,4,8};
    u32 units = GetDialogBaseUnits();
    if (!h || GetWindowTextW(h,text,50) != 2 || !MapDialogRect(h,&r) || !r.right || !r.bottom ||
        r.right != (int)(units & 65535) || r.bottom != (int)(units >> 16) || !DestroyWindow(h)) return 8;
    if (DialogBoxIndirectParamW(self,minimal,0,proc,99) != 0x1234567887654321ull ||
        DialogBoxParamW(self,ID(7),0,proc,55) != 987 || failures || commands != 2 ||
        initializations != 4) return 9;
    return PRINT("GUI resource dialogs OK\n") ? 0 : 10;
}
