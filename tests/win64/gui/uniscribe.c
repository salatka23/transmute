#include "api.h"

// Uniscribe the way a program lays out a line itself: items, glyphs, widths,
// visual order, carets and drawing, then the string functions that do it all.
typedef struct { u16 bits, state; } analysis;
typedef struct { int position; analysis a; } item;
typedef struct { int along, up; } offset;
typedef struct { int a; u32 b; int c; } abc;
typedef struct { int x, y; } point;
typedef struct { int left, top, right, bottom; } rect;
typedef struct { int height, width, escapement, orientation, weight; u8 italic, underline, strike, charset, out, clip, quality, pitch; u16 face[32]; } logfont;
typedef struct { u32 size; int width, height; u16 planes, bits; u32 compression, image; int px, py; u32 used, important; } header;
typedef struct { u32 first, second; } properties;
IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);
IMPORT handle CreateDIBSection(handle, const void*, u32, void**, handle, u32);
IMPORT handle SelectObject(handle, handle);
IMPORT int DeleteObject(handle);
IMPORT handle CreateFontIndirectW(const logfont*);
IMPORT int GetTextExtentPoint32W(handle, const u16*, int, point*);
IMPORT int PatBlt(handle, int, int, int, int, u32);
IMPORT u32 ScriptItemize(const u16*, int, int, const u32*, const u16*, item*, int*);
IMPORT u32 ScriptGetProperties(const properties***, int*);
IMPORT u32 ScriptShape(handle, void**, const u16*, int, int, analysis*, u16*, u16*, u16*, int*);
IMPORT u32 ScriptPlace(handle, void**, const u16*, int, const u16*, analysis*, int*, offset*, abc*);
IMPORT u32 ScriptTextOut(handle, void**, int, int, u32, const rect*, const analysis*, const u16*, int, const u16*, int, const int*, const int*, const offset*);
IMPORT u32 ScriptLayout(int, const u8*, int*, int*);
IMPORT u32 ScriptBreak(const u16*, int, const analysis*, u8*);
IMPORT u32 ScriptJustify(const u16*, const int*, int, int, int, int*);
IMPORT u32 ScriptGetLogicalWidths(const analysis*, int, int, const int*, const u16*, const u16*, int*);
IMPORT u32 ScriptCPtoX(int, int, int, int, const u16*, const u16*, const int*, const analysis*, int*);
IMPORT u32 ScriptXtoCP(int, int, int, const u16*, const u16*, const int*, const analysis*, int*, int*);
IMPORT u32 ScriptFreeCache(void**);
IMPORT u32 ScriptStringAnalyse(handle, const void*, int, int, int, u32, int, const u32*, const u16*, const int*, const void*, const u8*, void**);
IMPORT u32 ScriptStringOut(void*, int, int, u32, const rect*, int, int, int);
IMPORT u32 ScriptStringCPtoX(void*, int, int, int*);
IMPORT u32 ScriptStringXtoCP(void*, int, int*, int*);
IMPORT const point* ScriptString_pSize(void*);
IMPORT const int* ScriptString_pcOutChars(void*);
IMPORT u32 ScriptStringFree(void**);

static handle dc;
static u32* pixels;
static void* cache;

static int ink(int left, int right) {
    int count = 0;
    for (int y = 0; y < 60; ++y) for (int x = left; x < right; ++x) count += (pixels[y * 300 + x] & 0xffffff) != 0xffffff;
    return count;
}
static void clear(void) { PatBlt(dc, 0, 0, 300, 60, 0xff0062); }

// "ab " then Hebrew shin, lamed, then " 12" in a left-to-right paragraph.
static const u16 mixed[] = {'a', 'b', ' ', 0x5e9, 0x5dc, ' ', '1', '2'};

static int items(void) {
    item out[8];
    int count = 0, total = 0;
    const u32 control = 0;
    const u16 state = 0;
    const properties** known = 0;
    if (ScriptItemize(mixed, 8, 8, &control, &state, out, &count) || count != 3) return 1;
    if (out[0].position != 0 || out[1].position != 3 || out[2].position != 6 || out[3].position != 8) return 2;
    if ((out[0].a.state & 31) || (out[1].a.state & 31) != 1 || !(out[1].a.bits & 0x400) || (out[2].a.state & 31) != 2) return 3;
    if (ScriptItemize(mixed, 8, 3, &control, &state, out, &count) != 0x8007000eu) return 4;
    if (ScriptGetProperties(&known, &total) || total < 10) return 5;
    // Hebrew is complex, Latin is not, and digits are numeric.
    if (!(known[out[1].a.bits & 0x3ff]->first & 0x20000) || (known[out[0].a.bits & 0x3ff]->first & 0x20000)) return 6;
    if (!(known[out[2].a.bits & 0x3ff]->first & 0x10000)) return 7;
    const u8 levels[] = {0, 1, 2};
    int visual[3], logical[3];
    if (ScriptLayout(3, levels, visual, logical) || visual[0] != 0 || visual[1] != 2 || visual[2] != 1 || logical[1] != 2) return 8;
    return 0;
}

static int glyphs(void) {
    static const u16 word[] = {'W', 'i', ' ', 'm'};
    static const u16 hebrew[] = {0x5e9, 0x5dc};
    item out[4];
    u16 ids[8], clusters[8], marks[8];
    int count = 0, widths[8], wide[8], x = 0, at = 0, trailing = 0;
    offset offsets[8];
    abc total;
    point size;
    u8 breaks[4];
    if (ScriptItemize(word, 4, 4, 0, 0, out, 0)) return 20;
    if (ScriptShape(0, &cache, word, 4, 8, &out[0].a, ids, clusters, marks, &count) != 0x8000000au || cache) return 21;
    if (ScriptShape(dc, &cache, word, 4, 8, &out[0].a, ids, clusters, marks, &count) || count != 4 || !cache) return 22;
    if (ScriptPlace(dc, &cache, ids, 4, marks, &out[0].a, widths, offsets, &total)) return 23;
    // The widths are the ones GDI measures.
    GetTextExtentPoint32W(dc, word, 4, &size);
    if (widths[0] + widths[1] + widths[2] + widths[3] != size.x || total.a + (int)total.b + total.c != size.x || widths[0] <= widths[1]) return 24;
    if (ScriptCPtoX(1, 1, 4, 4, clusters, marks, widths, &out[0].a, &x) || x != widths[0] + widths[1]) return 25;
    if (ScriptXtoCP(widths[0] + 1, 4, 4, clusters, marks, widths, &out[0].a, &at, &trailing) || at != 1 || trailing) return 26;
    if (ScriptXtoCP(-1, 4, 4, clusters, marks, widths, &out[0].a, &at, &trailing) || at != -1 || trailing != 1) return 27;
    if (ScriptBreak(word, 4, &out[0].a, breaks) || breaks[0] & 1 || !(breaks[2] & 2) || !(breaks[3] & 1) || !(breaks[3] & 8) || breaks[1] & 9) return 28;
    // Extra width goes to the space.
    if (ScriptJustify(marks, widths, 4, 10, 0, wide) || wide[2] != widths[2] + 10 || wide[0] != widths[0]) return 29;
    clear();
    if (ScriptTextOut(dc, &cache, 10, 5, 0, 0, &out[0].a, 0, 0, ids, 4, widths, wide, offsets)) return 30;
    if (!ink(10, 10 + widths[0]) || ink(11 + widths[0] + widths[1], 9 + widths[0] + widths[1] + wide[2]) || !ink(10 + size.x + 10 - widths[3], 20 + size.x)) return 31;
    // Right-to-left glyphs come in visual order.
    u16 straight[2];
    int logical[2];
    if (ScriptItemize(hebrew, 2, 4, 0, 0, out, 0) || !(out[0].a.bits & 0x400)) return 32;
    if (ScriptShape(dc, &cache, hebrew, 2, 8, &out[0].a, ids, clusters, marks, &count) || count != 2 || clusters[0] != 1 || clusters[1] != 0) return 33;
    if (ScriptPlace(dc, &cache, ids, 2, marks, &out[0].a, widths, offsets, 0) || !widths[0] || !widths[1]) return 34;
    if (ScriptGetLogicalWidths(&out[0].a, 2, 2, widths, clusters, marks, logical) || logical[0] != widths[1] || logical[1] != widths[0]) return 35;
    if (ScriptCPtoX(0, 0, 2, 2, clusters, marks, widths, &out[0].a, &x) || x != widths[0] + widths[1]) return 36;
    out[0].a.bits |= 0x4000; // fLogicalOrder
    if (ScriptShape(dc, &cache, hebrew, 2, 8, &out[0].a, straight, clusters, marks, &count) || straight[0] != ids[1] || straight[1] != ids[0] || clusters[1] != 1) return 37;
    return ScriptFreeCache(&cache) || cache ? 38 : 0;
}

static int strings(void) {
    void* text = 0;
    int x = 0, y = 0, at = 0, trailing = 0;
    const u32 control = 0;
    const u16 state = 0;
    if (ScriptStringAnalyse(dc, mixed, 8, 32, -1, 0x80, 0, &control, &state, 0, 0, 0, &text) || !text) return 50;
    const point size = *ScriptString_pSize(text);
    if (size.x <= 0 || size.y <= 0 || *ScriptString_pcOutChars(text) != 8) return 51;
    // The digits stand left of the Hebrew word they follow.
    if (ScriptStringCPtoX(text, 3, 0, &x) || ScriptStringCPtoX(text, 6, 0, &y) || x != size.x || y >= x) return 52;
    if (ScriptStringXtoCP(text, size.x - 1, &at, &trailing) || at != 3 || trailing) return 53;
    clear();
    if (ScriptStringOut(text, 10, 5, 0, 0, 0, 0, 0) || !ink(10, 10 + size.x) || ink(12 + size.x, 300)) return 54;
    const int plain = ink(0, 300);
    if (ScriptStringOut(text, 10, 5, 0, 0, 0, 2, 0) || ink(0, 300) <= plain) return 55; // the selection has a background
    if (ScriptStringFree(&text) || text) return 56;
    // Clipped to half the width, fewer characters come out.
    if (ScriptStringAnalyse(dc, mixed, 8, 32, -1, 0x84, size.x / 2, 0, 0, 0, 0, 0, &text)) return 57;
    if (*ScriptString_pcOutChars(text) >= 8 || ScriptString_pSize(text)->x > size.x / 2) return 58;
    if (ScriptStringFree(&text)) return 59;
    static const u16 columns[] = {'a', '\t', 'b'};
    if (ScriptStringAnalyse(dc, columns, 3, 32, -1, 0x82, 0, 0, 0, 0, 0, 0, &text)) return 60;
    if (ScriptStringCPtoX(text, 2, 0, &x) || ScriptStringCPtoX(text, 1, 0, &y) || x - y < 20) return 61;
    return ScriptStringFree(&text) ? 62 : 0;
}

int entry(void) {
    header info = {40, 300, -60, 1, 32, 0, 0, 0, 0, 0, 0};
    logfont font = {-24, 0, 0, 0, 400};
    static const u16 face[] = {'T', 'a', 'h', 'o', 'm', 'a'};
    for (int i = 0; i < 6; ++i) font.face[i] = face[i];
    dc = CreateCompatibleDC(0);
    const handle bitmap = CreateDIBSection(dc, &info, 0, (void**)&pixels, 0, 0), old = SelectObject(dc, bitmap);
    const handle made = CreateFontIndirectW(&font), before = SelectObject(dc, made);
    if (!old || !before) return 100;
    int bad = items();
    if (!bad) bad = glyphs();
    if (!bad) bad = strings();
    if (bad) return bad;
    SelectObject(dc, before);
    SelectObject(dc, old);
    if (!DeleteObject(made) || !DeleteObject(bitmap) || !DeleteDC(dc)) return 101;
    return PRINT("Uniscribe OK\n") ? 0 : 102;
}
