#include "api.h"

typedef u32 (*notify)(handle,u32,u64,u64,u64);
#pragma pack(push,1)
typedef struct { int id; const u16* label; } choice;
typedef struct {
    u32 size;
    handle parent,instance;
    u32 flags,common;
    const u16 *title,*icon,*instruction,*content;
    u32 buttons;
    const choice* choices;
    int default_button;
    u32 radios;
    const choice* alternatives;
    int default_radio;
    const u16 *verification,*expanded,*expand,*collapse,*footer_icon,*footer;
    notify callback;
    u64 data;
    u32 width;
} config;
#pragma pack(pop)
_Static_assert(sizeof(config)==160 && sizeof(choice)==12,"Packed Win64 task dialog records");
IMPORT u32 TaskDialogIndirect(const config*,int*,int*,int*);
IMPORT int IsWindow(handle);
IMPORT int GetDlgItemTextW(handle,int,u16*,int);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT int PostMessageW(handle,u32,u64,u64);

static const choice options[]={{201,W("Keep")},{202,W("Continue")}};
static const choice radios[]={{301,W("First")},{302,W("Second")}};
static config dialog;
static int visits,errors,buttons;
static u16 text[64];

static u32 event(handle h,u32 id,u64 w,u64 l,u64 cookie) {
    (void)l;
    if (cookie != 0xff00112233445566ull) ++errors;
    if (id == 7) visits |= 1; // TDN_DIALOG_CONSTRUCTED
    if (id == 0) { // TDN_CREATED
        if (!IsWindow(h) || GetDlgItemTextW(h,201,text,64) != 4 || text[0] != 'K') ++errors;
        visits |= 2;
        SendMessageW(h,0x466,201,0); // TDM_CLICK_BUTTON, vetoed by the callback.
        SendMessageW(h,0x46e,302,0);
        SendMessageW(h,0x471,1,0);
        if (!PostMessageW(h,0x466,202,0)) ++errors;
    }
    if (id == 2) {
        ++buttons;
        if (w == 201) return 1; // S_FALSE keeps the dialog active.
        if (w != 202) ++errors;
        visits |= 4;
    }
    if (id == 6 && w == 302) visits |= 8;
    if (id == 8 && w == 1) visits |= 16;
    if (id == 5 && !IsWindow(h)) visits |= 32;
    return 0;
}

int entry(void) {
    int answer=0,radio=0,checked=0;
    dialog.size=159;
    if (TaskDialogIndirect(&dialog,&answer,0,0) != 0x80070057u) return 1;
    dialog.size=sizeof(dialog);
    dialog.buttons=2;
    if (TaskDialogIndirect(&dialog,&answer,0,0) != 0x80070057u) return 2;
    dialog.choices=options;
    dialog.title=W("Owned task");
    dialog.instruction=W("Choose an option");
    dialog.content=W("Only the guest supplies the answer.");
    dialog.radios=2;
    dialog.alternatives=radios;
    dialog.default_radio=301;
    dialog.verification=W("Remember");
    dialog.callback=event;
    dialog.data=0xff00112233445566ull;
    if (TaskDialogIndirect(&dialog,&answer,&radio,&checked) || answer!=202 || radio!=302 ||
        checked!=1 || visits!=63 || errors || buttons!=2) return 3;
    // A headless runtime must not select a response on behalf of the user.
    dialog.callback=0;
    answer=42;
    if (TaskDialogIndirect(&dialog,&answer,0,0)!=0x800705b3u || answer!=42) return 4;
    return PRINT("GUI task dialog callbacks OK\n") ? 0 : 5;
}
