#include "api.h"

typedef struct {
    int height,width,escapement,orientation,weight;
    u8 italic,underline,strikeout,charset,out_precision,clip_precision,quality,pitch;
    u16 name[32];
} font;
typedef struct {
    int height,ascent,descent,internal,external,average,maximum,weight,overhang,aspect_x,aspect_y;
    u16 first,last,fallback,space;
    u8 italic,underline,strikeout,pitch,charset;
} metrics;
typedef struct { int width,height; } size;
_Static_assert(sizeof(font) == 92 && sizeof(metrics) == 60, "Win64 GDI records");

IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT handle CreateFontW(int,int,int,int,int,u32,u32,u32,u32,u32,u32,u32,u32,const u16*);
IMPORT handle CreateFontIndirectW(const font*);
IMPORT handle GetStockObject(int);
IMPORT handle SelectObject(handle,handle);
IMPORT int GetObjectW(handle,int,void*);
IMPORT int DeleteObject(handle);
IMPORT int GetTextMetricsW(handle,metrics*);
IMPORT int GetTextExtentPoint32W(handle,const u16*,int,size*);
IMPORT int GetTextExtentPoint32A(handle,const char*,int,size*);
IMPORT int GetTextExtentExPointW(handle,const u16*,int,int,int*,int*,size*);
IMPORT int TextOutW(handle,int,int,const u16*,int);
IMPORT u32 GetPixel(handle,int,int);
IMPORT int SaveDC(handle);
IMPORT int RestoreDC(handle,int);

static font description;
static int widths[4];
int entry(void) {
    handle dc = GetDC(0);
    if (!dc) return 1;
    handle small = CreateFontW(-12,0,0,0,400,0,0,0,1,0,0,0,0x31,W("Monospace"));
    if (!small || GetObjectW(small,0,0) != sizeof(font) ||
        GetObjectW(small,sizeof(font),&description) != sizeof(font) || description.height != -12 ||
        description.weight != 400 || description.name[0] != 'M' || description.name[8] != 'e') return 2;
    handle original = SelectObject(dc,small);
    if (!original || DeleteObject(small)) return 3;
    metrics m;
    if (!GetTextMetricsW(dc,&m) || m.height != m.ascent + m.descent || m.height - m.internal != 12 ||
        m.average <= 0 || m.maximum < m.average || m.pitch & 1 || m.weight != 400) return 4;
    size wide, narrow, four;
    if (!GetTextExtentPoint32W(dc,W("WiWi"),4,&wide) ||
        !GetTextExtentPoint32A(dc,"iWiW",4,&narrow) || wide.width != narrow.width ||
        wide.width <= 0 || wide.height != m.height || wide.height != narrow.height) return 5;
    int count = 0;
    if (!GetTextExtentExPointW(dc,W("WiWi"),4,wide.width,&count,widths,&four) ||
        count != 4 || widths[0] <= 0 || widths[0] >= widths[1] || widths[2] >= widths[3] ||
        widths[3] != four.width || four.width != wide.width) return 6;
    if (!GetTextExtentExPointW(dc,W("WiWi"),4,widths[1],&count,0,&four) || count != 2) return 7;
    int save = SaveDC(dc);
    description.height = -28; description.weight = 700; description.underline = 1;
    handle large = CreateFontIndirectW(&description);
    if (!save || !large || SelectObject(dc,large) != small || !GetTextMetricsW(dc,&m) ||
        m.height - m.internal != 28 || !m.underline || m.weight != 700 ||
        !GetTextExtentPoint32W(dc,W("WiWi"),4,&four) || four.width <= wide.width) return 8;
    if (!TextOutW(dc,0,0,W("WiWi"),4)) return 9;
    int ink = 0;
    for (int y=0; !ink && y<32; ++y)
        for (int x=0; !ink && x<20; ++x) ink = GetPixel(dc,x,y) != 0x00ffffff;
    if (!ink || !RestoreDC(dc,-1) || RestoreDC(dc,save) || !DeleteObject(large)) return 10;
    if (!GetTextMetricsW(dc,&m) || m.height - m.internal != 12 || m.underline ||
        SelectObject(dc,GetStockObject(17)) != small || !DeleteObject(small) || !ReleaseDC(0,dc)) return 11;
    return PRINT("GUI font metrics and selection OK\n") ? 0 : 12;
}
