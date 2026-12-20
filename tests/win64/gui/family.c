#include "api.h"

typedef struct {
    int height,width,escapement,orientation,weight;
    u8 italic,underline,strike,charset,out_precision,clip_precision,quality,pitch;
    u16 name[32];
} font;
typedef struct { font logical; u16 full[64],style[32],script[32]; } family;
typedef struct {
    int height,ascent,descent,internal,external,average,maximum,weight,overhang,ratio_x,ratio_y;
    u16 first,last,fallback,space;
    u8 italic,underline,strike,pitch,charset;
    u32 flags,em,cell,average_units,unicode[4],codepages[2];
} metrics;
_Static_assert(sizeof(font) == 92 && sizeof(family) == 348 && sizeof(metrics) == 100,
               "Win64 ENUMLOGFONTEXW and NEWTEXTMETRICEXW");
typedef int (*visit)(const family*,const metrics*,u32,u64);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT int EnumFontFamiliesExW(handle,const font*,visit,u64,u32);

static font query, selected;
static int visits,errors;
static int inspect(const family* f,const metrics* m,u32 type,u64 context) {
    ++visits;
    if (!f->logical.name[0] || f->logical.name[31] || !f->full[0] || f->full[63] || !f->style[0] ||
        f->style[31] || f->script[31] || !type || m->height != m->ascent + m->descent ||
        m->height < 1 || m->average < 1 || m->maximum < m->average || m->charset != f->logical.charset ||
        m->weight != f->logical.weight || ((type & 4) && (!m->em || !m->cell))) ++errors;
    if (context == 0x12345678abcdefffull) {
        for (u32 i=0;i<32;++i) selected.name[i]=f->logical.name[i];
        return 0;
    }
    if (context != 42) ++errors;
    for (u32 i=0;i<32;++i)
        if (selected.name[i] != f->logical.name[i]) ++errors;
    return 37;
}

int entry(void) {
    handle dc=GetDC(0);
    query.charset=selected.charset=1;
    if (!dc || EnumFontFamiliesExW(dc,&query,inspect,0x12345678abcdefffull,0) || errors || visits != 1 ||
        query.name[0] || !selected.name[0]) return 1;
    visits=0;
    if (EnumFontFamiliesExW(dc,&selected,inspect,42,0) != 37 || errors || !visits) return 2;
    visits=0;
    for (u32 i=0;i<31;++i) selected.name[i]=0x2603;
    EnumFontFamiliesExW(dc,&selected,inspect,42,0);
    if (visits || errors || !ReleaseDC(0,dc)) return 3;
    return PRINT("GUI CoreText family callbacks OK\n") ? 0 : 4;
}
