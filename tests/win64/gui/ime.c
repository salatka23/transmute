#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style;
    wndproc proc;
    int class_extra, window_extra;
    handle instance, icon, cursor, background;
    const u16 *menu_name, *class_name;
} window_class;
typedef struct { u32 style; int x,y,left,top,right,bottom; } position;
typedef struct { u32 index; position form; } candidate;
typedef struct { int height,width,angle,orientation,weight; u8 props[8]; u16 face[32]; } font;
_Static_assert(sizeof(font)==92 && sizeof(position)==28 && sizeof(candidate)==32,"IME structures");
IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT handle SetFocus(handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT handle ImmGetContext(handle);
IMPORT int ImmReleaseContext(handle,handle);
IMPORT int ImmGetCompositionWindow(handle,position*);
IMPORT int ImmSetCompositionWindow(handle,const position*);
IMPORT int ImmGetCandidateWindow(handle,u32,candidate*);
IMPORT int ImmSetCandidateWindow(handle,const candidate*);
IMPORT int ImmGetCompositionFontW(handle,font*);
IMPORT int ImmSetCompositionFontW(handle,const font*);
IMPORT int ImmGetCompositionStringW(handle,u32,void*,u32);
IMPORT int ImmSetCompositionStringW(handle,u32,const void*,u32,const void*,u32);
IMPORT int ImmNotifyIME(handle,u32,u32,u32);

static const u16 word[]=L"東🚀";
static unsigned starts,ends,updates,results,errors;
static u64 proc(handle win,u32 id,u64 first,u64 second) {
    if (id==0x10d) { ++starts; return 0; }
    if (id==0x10e) { ++ends; return 0; }
    if (id==0x10f) {
        handle context=ImmGetContext(win);
        int property=(second&0x800) ? 0x800 : 8;
        u16 text[4]={1,2,3,4};
        if (!context || ImmGetCompositionStringW(context,property,0,0)!=6 ||
            ImmGetCompositionStringW(context,property,text,8)!=6 || text[0]!=0x6771 ||
            text[1]!=0xd83d || text[2]!=0xde80 || text[3]!=4 || !ImmReleaseContext(win,context)) ++errors;
        if (property==8) ++updates; else ++results;
        return 0;
    }
    return DefWindowProcW(win,id,first,second);
}

u32 entry(void) {
    window_class cls={0,proc,0,0,GetModuleHandleW(0),0,0,0,0,W("Composition")};
    if (!RegisterClassW(&cls)) return 1;
    handle win=CreateWindowExW(0,cls.class_name,W(""),0x90000000,0,0,80,40,0,0,cls.instance,0);
    if (!win || ImmGetContext((handle)1)) return 2;
    SetFocus(win);
    handle context=ImmGetContext(win);
    if (!context || ImmGetContext(win)!=context || ImmReleaseContext(win,(handle)2) ||
        !ImmReleaseContext(win,context)) return 3;
    position where={2,-7,11,0,0,60,30}, actual;
    candidate cand={1,{0x40,14,18,0,0,30,20}}, copy;
    font style={-13,0,0,0,600,{0},L"Example"}, got;
    if (!ImmSetCompositionWindow(context,&where) || !ImmGetCompositionWindow(context,&actual) ||
        actual.style!=2 || actual.x!=-7 || actual.bottom!=30 ||
        !ImmSetCompositionFontW(context,&style) || !ImmGetCompositionFontW(context,&got) ||
        got.height!=-13 || got.weight!=600 || got.face[6]!='e') return 4;
    if (!ImmSetCandidateWindow(context,&cand) || !ImmGetCandidateWindow(context,1,&copy) ||
        copy.form.style!=0x40 || copy.form.x!=14 || ImmGetCandidateWindow(context,4,&copy)) return 5;
    if (ImmGetCompositionStringW(context,8,0,0)!=-1 ||
        ImmSetCompositionStringW(context,9,word,5,0,0) ||
        !ImmSetCompositionStringW(context,9,word,6,W("a"),2) ||
        ImmGetCompositionStringW(context,1,0,0)!=2 || ImmGetCompositionStringW(context,128,0,0)!=3 ||
        !ImmNotifyIME(context,0x15,1,0)) return 6;
    if (starts!=1 || updates!=1 || results!=1 || ends!=1 || errors) return 7;
    if (!ImmSetCompositionStringW(context,9,word,6,0,0) ||
        !ImmNotifyIME(context,0x15,4,0) || results!=1 || ends!=2 ||
        ImmGetCompositionStringW(context,8,0,0)!=-1) return 8;
    if (!ImmReleaseContext(win,context) || ImmReleaseContext(win,context) ||
        !DestroyWindow(win) || ImmGetContext(win)) return 9;
    return PRINT("GUI input composition and cancellation OK\n") ? 0 : 10;
}
