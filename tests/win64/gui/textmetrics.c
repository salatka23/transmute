// Glyph-level GDI font queries against the CoreText face and the USER32
// text helpers that draw through the DC text primitives.
#include "api.h"

int _fltused;

typedef struct { int left, top, right, bottom; } rect;
typedef struct { u32 size; int width, height; u16 planes, depth; u32 compression, image_size; int xres, yres; u32 used, important; } bitmap_header;
typedef struct { int a; u32 b; int c; } abc;
typedef struct { float a, b, c; } abc_float;
typedef struct { u32 box_x, box_y; int origin_x, origin_y; short step_x, step_y; } glyph_metrics;
typedef struct { u32 size, pad; u16 *out; u32 *order; int *dx, *caret; char *kind; u16 *glyphs; u32 count; int fit; } placement;

IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);
IMPORT handle CreateDIBSection(handle, const bitmap_header*, u32, void**, handle, u32);
IMPORT handle SelectObject(handle, handle);
IMPORT int DeleteObject(handle);
IMPORT handle GetStockObject(int);
IMPORT u32 GetPixel(handle, int, int);
IMPORT int PatBlt(handle, int, int, int, int, u32);
IMPORT handle CreateFontW(int, int, int, int, int, u32, u32, u32, u32, u32, u32, u32, u32, const u16*);
IMPORT int GetCharWidth32W(handle, u32, u32, int*);
IMPORT int GetCharWidthA(handle, u32, u32, int*);
IMPORT int GetCharABCWidthsW(handle, u32, u32, abc*);
IMPORT int GetCharABCWidthsFloatW(handle, u32, u32, abc_float*);
IMPORT int GetCharABCWidthsI(handle, u32, u32, u16*, abc*);
IMPORT u32 GetGlyphOutlineW(handle, u32, u32, glyph_metrics*, u32, void*, const int*);
IMPORT u32 GetOutlineTextMetricsW(handle, u32, void*);
IMPORT u32 GetOutlineTextMetricsA(handle, u32, void*);
IMPORT u32 GetFontData(handle, u32, u32, void*, u32);
IMPORT u32 GetCharacterPlacementW(handle, const u16*, int, int, placement*, u32);
IMPORT int GetTextExtentPoint32W(handle, const u16*, int, int*);
IMPORT int GetTextMetricsW(handle, void*);
IMPORT int TranslateCharsetInfo(u32*, u32*, u32);
IMPORT int EnumFontFamiliesW(handle, const u16*, void*, u64);
IMPORT int AddFontResourceExW(const u16*, u32, void*);
IMPORT int GetWorldTransform(handle, float*);
IMPORT int SetWorldTransform(handle, const float*);
IMPORT int ModifyWorldTransform(handle, const float*, u32);
IMPORT u32 SetTextColor(handle, u32);
IMPORT int TabbedTextOutW(handle, int, int, const u16*, int, int, const int*, int);
IMPORT u32 GetTabbedTextExtentW(handle, const u16*, int, int, const int*);
IMPORT int GrayStringW(handle, handle, void*, u64, int, int, int, int, int);
IMPORT int DrawTextA(handle, const char*, int, rect*, u32);
IMPORT int DrawStateW(handle, handle, void*, u64, u64, int, int, int, int, u32);
IMPORT int DrawIcon(handle, int, int, handle);
IMPORT int InvertRect(handle, const rect*);
IMPORT handle LoadIconW(handle, const u16*);
IMPORT int FillRect(handle, const rect*, handle);

static int families;
static int __stdcall each_family(const void *font, const void *metric, u32 type, u64 data) {
    (void)font; (void)metric; (void)type; (void)data;
    return ++families < 3;
}
static int painted(handle dc, int x0, int y0, int x1, int y1) {
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x)
            if (GetPixel(dc, x, y) != 0xffffff) return 1;
    return 0;
}
static int complex_calls;
static int __stdcall complex(handle dc, u64 l, u64 w, int cx, int cy) {
    (void)dc; (void)l; (void)w; (void)cx; (void)cy;
    ++complex_calls;
    return 1;
}

static const u16 face[] = {'A', 'r', 'i', 'a', 'l', 0};
static const int identity[4] = {0x10000, 0, 0, 0x10000};

int entry(void) {
    bitmap_header header = {sizeof(header), 200, -100, 1, 32, 0, 0, 0, 0, 0, 0};
    void *bits = 0;
    handle dc = CreateCompatibleDC(0), section = CreateDIBSection(0, &header, 0, &bits, 0, 0);
    if (!dc || !section || !SelectObject(dc, section)) return 1;
    handle font = CreateFontW(-20, 0, 0, 0, 400, 0, 0, 0, 0, 0, 0, 0, 0, face);
    SelectObject(dc, font);

    // Advance widths agree with text extents and ABC spacing.
    int widths[3], ascii[2];
    static const u16 iw[] = {'i', 'W'};
    int extent[2];
    if (!GetCharWidth32W(dc, 'i', 'i', widths) || !GetCharWidth32W(dc, 'W', 'W', widths + 1) || widths[0] >= widths[1]) return 2;
    if (!GetTextExtentPoint32W(dc, iw, 2, extent) || extent[0] < widths[0] + widths[1] - 2 || extent[0] > widths[0] + widths[1] + 2) return 3;
    if (!GetCharWidthA(dc, 'a', 'b', ascii) || ascii[0] <= 0 || GetCharWidth32W(dc, 'b', 'a', widths)) return 4;
    abc spacing[2];
    if (!GetCharABCWidthsW(dc, 'W', 'X', spacing) || spacing[0].a + (int)spacing[0].b + spacing[0].c != widths[1] ||
        spacing[0].b == 0) return 5;
    abc_float spacing_f;
    if (!GetCharABCWidthsFloatW(dc, 'W', 'W', &spacing_f) || spacing_f.b <= 0) return 6;
    abc by_index;
    if (!GetCharABCWidthsI(dc, 0, 1, 0, &by_index)) return 7;

    // Glyph metrics, coverage and outlines.
    glyph_metrics gm;
    if (GetGlyphOutlineW(dc, 'H', 0, &gm, 0, 0, identity) == 0xffffffff || gm.box_x == 0 || gm.box_y < 8 ||
        gm.step_x <= 0 || gm.origin_y <= 0) return 8;
    u32 gray_size = GetGlyphOutlineW(dc, 'H', 6, &gm, 0, 0, identity);
    if (gray_size == 0xffffffff || gray_size < ((gm.box_x + 3) & ~3u) * gm.box_y) return 9;
    static u8 coverage[16384];
    if (gray_size > sizeof(coverage) || GetGlyphOutlineW(dc, 'H', 6, &gm, sizeof(coverage), coverage, identity) == 0xffffffff) return 10;
    int inked = 0;
    for (u32 i = 0; i < gray_size; ++i) { if (coverage[i] > 64) return 11; if (coverage[i] == 64) ++inked; }
    if (!inked) return 12;
    u32 outline_size = GetGlyphOutlineW(dc, 'O', 2, &gm, 0, 0, identity);
    static u8 outline[16384];
    if (outline_size == 0xffffffff || outline_size < 24 || outline_size > sizeof(outline) ||
        GetGlyphOutlineW(dc, 'O', 2, &gm, sizeof(outline), outline, identity) == 0xffffffff) return 13;
    if (((u32*)outline)[1] != 24 || ((u32*)outline)[0] > outline_size) return 14; // TT_POLYGON_TYPE
    if (GetGlyphOutlineW(dc, 'O', 3, &gm, 0, 0, identity) == 0xffffffff) return 15;
    if (GetGlyphOutlineW(dc, 'O', 2, &gm, 4, outline, identity) != 0xffffffff) return 16; // too small

    // OUTLINETEXTMETRIC: size, EM square and string offsets.
    static u8 otm[1024];
    u32 otm_size = GetOutlineTextMetricsW(dc, 0, 0);
    if (otm_size < 232 || otm_size > sizeof(otm) || GetOutlineTextMetricsW(dc, sizeof(otm), otm) != otm_size) return 17;
    if (*(u32*)otm != otm_size || *(u32*)(otm + 96) < 16) return 18;
    u64 family_offset = *(u64*)(otm + 200);
    if (family_offset < 232 || family_offset >= otm_size || *(u16*)(otm + family_offset) != 'A') return 19;
    if (GetOutlineTextMetricsA(dc, sizeof(otm), otm) == 0 || otm[*(u64*)(otm + 200)] != 'A') return 20;

    // Font tables are big-endian sfnt data.
    u8 head[54];
    const u32 head_tag = 'h' | 'e' << 8 | 'a' << 16 | 'd' << 24;
    u32 head_size = GetFontData(dc, head_tag, 0, 0, 0);
    if (head_size < 54 || GetFontData(dc, head_tag, 0, head, sizeof(head)) != sizeof(head)) return 21;
    if (head[12] != 0x5f || head[13] != 0x0f || head[14] != 0x3c || head[15] != 0xf5) return 22;
    u8 file[12];
    u32 whole = GetFontData(dc, 0, 0, 0, 0);
    if (whole == 0xffffffff || whole <= head_size || GetFontData(dc, 0, 0, file, 12) != 12 || (file[4] << 8 | file[5]) < 4) return 23;
    if (GetFontData(dc, 'z' | 'z' << 8 | 'z' << 16 | 'z' << 24, 0, 0, 0) != 0xffffffff) return 24;

    // Placement: advances add up to the returned width.
    static const u16 word[] = {'W', 'a', 'v', 'e'};
    int dx[4];
    u16 glyphs[4];
    placement results = {sizeof(results), 0, 0, 0, dx, 0, 0, glyphs, 4, 0};
    u32 placed = GetCharacterPlacementW(dc, word, 4, 0, &results, 0);
    if (!placed || results.count != 4 || (int)(placed & 0xffff) != dx[0] + dx[1] + dx[2] + dx[3] || !glyphs[0]) return 25;

    // Charsets, enumeration and font resources.
    u32 info[8];
    if (!TranslateCharsetInfo((u32*)(u64)1251, info, 2) || info[0] != 204 || info[7 - 1] != 4) return 26;
    u32 signature[2] = {1u << 17, 0};
    if (!TranslateCharsetInfo(signature, info, 3) || info[0] != 128 || info[1] != 932) return 27;
    if (!EnumFontFamiliesW(dc, 0, (void*)each_family, 0) && families < 3) {
        if (!families) return 28;
    }
    static const u16 file_name[] = {'x', '.', 't', 't', 'f', 0};
    if (AddFontResourceExW(file_name, 0x10, 0)) return 29;
    float xform[6] = {0};
    if (!GetWorldTransform(dc, xform) || xform[0] != 1 || xform[3] != 1 || SetWorldTransform(dc, xform) ||
        !ModifyWorldTransform(dc, 0, 1)) return 30;

    // USER32 text helpers draw through the DC.
    rect all = {0, 0, 200, 100};
    handle white = GetStockObject(0);
    static const u16 tabbed[] = {'a', '\t', 'b'};
    const int stop = 100;
    u32 tab_extent = GetTabbedTextExtentW(dc, tabbed, 3, 1, &stop);
    if ((int)(tab_extent & 0xffff) <= 100 || (int)(tab_extent & 0xffff) > 140 || (tab_extent >> 16) < 10) return 31;
    FillRect(dc, &all, white);
    if (!TabbedTextOutW(dc, 0, 0, tabbed, 3, 1, &stop, 0) || !painted(dc, 100, 0, 130, 30) || painted(dc, 40, 0, 95, 30)) return 32;
    FillRect(dc, &all, white);
    rect box = {0, 0, 200, 100};
    if (DrawTextA(dc, "caf\xc3\xa9", -1, &box, 0) <= 0 || !painted(dc, 0, 0, 60, 30)) return 33;
    FillRect(dc, &all, white);
    static const u16 state_text[] = {'&', 'O', 'K', 0};
    if (!DrawStateW(dc, 0, 0, (u64)state_text, 0, 10, 10, 0, 0, 2 | 0x20) || !painted(dc, 10, 10, 60, 40)) return 34;
    if (!DrawStateW(dc, 0, (void*)complex, 0, 0, 0, 0, 5, 5, 0) || complex_calls != 1) return 35;
    FillRect(dc, &all, white);
    static const u16 gray_text[] = {'G', 'r', 'a', 'y', 0};
    if (!GrayStringW(dc, 0, 0, (u64)gray_text, 0, 0, 0, 0, 0) || !painted(dc, 0, 0, 60, 30)) return 36;
    FillRect(dc, &all, white);
    handle icon = LoadIconW(0, (const u16*)(u64)32512);
    if (!icon || !DrawIcon(dc, 50, 50, icon) || !painted(dc, 50, 50, 82, 82)) return 37;
    FillRect(dc, &all, white);
    rect invert = {0, 0, 4, 4};
    if (!InvertRect(dc, &invert) || GetPixel(dc, 1, 1) != 0 || GetPixel(dc, 5, 5) != 0xffffff) return 38;

    SelectObject(dc, GetStockObject(13));
    if (!DeleteObject(font) || !DeleteDC(dc) || !DeleteObject(section)) return 39;
    return PRINT("GUI text metrics OK\n") ? 0 : 40;
}
