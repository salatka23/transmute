// DirectWrite GDI interoperability: fonts from LOGFONTs and back, the
// system font collection, font faces from a DC, localized strings, and
// glyph runs drawn by a bitmap render target into its memory DC.
#include "api.h"
int _fltused;

typedef struct { u32 first; u16 second, third; u8 rest[8]; } guid;
typedef struct {
    int height, width, escapement, orientation, weight;
    u8 italic, underline, strike, charset, out_precision, clip_precision, quality, pitch;
    u16 face[32];
} logfont;
typedef struct { u16 units, ascent, descent; short gap; u16 cap, x_height; short underline_position;
                 u16 underline_thickness; short strike_position; u16 strike_thickness; } font_metrics;
typedef struct { int left; u32 advance; int right, top; u32 advance_height; int bottom, origin_y; } glyph_metrics;
typedef struct { handle face; float em; u32 count; const u16* glyphs; const float* advances; const void* offsets;
                 int sideways; u32 bidi; } glyph_run;
typedef struct { int left, top, right, bottom; } rect;
_Static_assert(sizeof(logfont) == 92 && sizeof(font_metrics) == 20 && sizeof(glyph_metrics) == 28 &&
               sizeof(glyph_run) == 48, "DirectWrite wire sizes");

static const guid factory_id = {0xb859ee5a, 0xd838, 0x4b5b, {0xa2, 0xe8, 0x1a, 0xdc, 0x7d, 0x93, 0xdb, 0x48}};
static const guid interop_id = {0x1edd9491, 0x9853, 0x4299, {0x89, 0x8f, 0x64, 0x32, 0x98, 0x3b, 0x6f, 0x3a}};
static const guid face_id = {0x5f49804d, 0x7024, 0x4d43, {0xbf, 0xa9, 0xd2, 0x59, 0x84, 0xf5, 0x38, 0x49}};
IMPORT u32 DWriteCreateFactory(u32, const guid*, handle*);
IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);
IMPORT handle SelectObject(handle, handle);
IMPORT int DeleteObject(handle);
IMPORT u32 GetPixel(handle, int, int);
IMPORT int PatBlt(handle, int, int, int, int, u32);
IMPORT handle CreateFontIndirectW(const logfont*);

typedef u32 (*query)(handle, const guid*, handle*);
typedef u32 (*get)(handle);
typedef u64 (*get_handle)(handle);
typedef u32 (*out)(handle, handle*);
typedef u32 (*out2)(handle, handle*, int);
typedef u32 (*from_logfont)(handle, const logfont*, handle*);
typedef u32 (*to_logfont)(handle, handle, logfont*, int*);
typedef u32 (*from_dc)(handle, handle, handle*);
typedef u32 (*make_target)(handle, handle, u32, u32, handle*);
typedef u32 (*find)(handle, const u16*, u32*, int*);
typedef u32 (*string_at)(handle, u32, u16*, u32);
typedef u32 (*index_out)(handle, u32, handle*);
typedef void (*metrics_out)(handle, font_metrics*);
typedef u32 (*font_metrics_out)(handle, font_metrics*);
typedef u32 (*indices)(handle, const u32*, u32, u16*);
typedef u32 (*design)(handle, const u16*, u32, glyph_metrics*, int);
typedef u32 (*table)(handle, u32, const void**, u32*, void**, int*);
typedef u32 (*has)(handle, u32, int*);
typedef u32 (*size_out)(handle, int*);
typedef u32 (*draw)(handle, float, float, u32, const glyph_run*, handle, u32, rect*);
#define SLOT(kind, obj, i) ((kind)(*(void***)(obj))[i])
#define RELEASE(obj) SLOT(get, obj, 2)(obj)
#define NOFONT 0x88985002u

static int same(const u16* a, const u16* b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}

static void copy(u16* to, const u16* from) { while ((*to++ = *from++)) {} }

static u32 word(const u8* p) { return (u32)p[0] << 8 | p[1]; }
// The glyph for a character in the format 4 subtable, which comes first.
static u32 mapped(const u8* cmap, u32 ch) {
    const u8* t = cmap + (word(cmap + 8) << 16 | word(cmap + 10));
    if (word(t) != 4) return 0;
    const u32 twice = word(t + 6);
    for (u32 i = 0; i < twice; i += 2) {
        if (word(t + 14 + i) < ch) continue;
        const u8 *start = t + 16 + twice + i, *delta = start + twice, *offset = delta + twice;
        if (word(start) > ch) return 0;
        if (!word(offset)) return (ch + word(delta)) & 0xffff;
        return word(offset + word(offset) + 2 * (ch - word(start)));
    }
    return 0;
}

int entry(void) {
    handle factory = 0, interop = 0, font = 0, other = 0, family = 0, names = 0, face = 0, collection = 0;
    if (DWriteCreateFactory(0, &factory_id, &factory) || !factory) return 1;
    if (SLOT(out, factory, 17)(factory, &interop) || !interop) return 2;
    if (SLOT(query, interop, 0)(interop, &interop_id, &other) || other != interop || RELEASE(other) != 1) return 3;

    // A LOGFONT names a family in the system collection.
    logfont lf = {0};
    lf.weight = 700;
    copy(lf.face, W("Helvetica"));
    if (SLOT(from_logfont, interop, 3)(interop, &lf, &font) || !font) return 4;
    if (SLOT(get, font, 4)(font) != 700 || SLOT(get, font, 6)(font) != 0) return 5;
    copy(lf.face, W("No Such Family 1234"));
    if (SLOT(from_logfont, interop, 3)(interop, &lf, &other) != NOFONT || other) return 6;
    logfont back = {0};
    int system = 0;
    if (SLOT(to_logfont, interop, 4)(interop, font, &back, &system) || !system || back.weight != 700 ||
        !same(back.face, W("Helvetica"))) return 7;

    // The family and its localized names.
    if (SLOT(out, font, 3)(font, &family) || !family || !SLOT(get, family, 4)(family)) return 8;
    if (SLOT(out, family, 6)(family, &names) || !names) return 9;
    u32 index = 99;
    int exists = 0;
    u16 text[64];
    if (SLOT(find, names, 4)(names, W("EN-us"), &index, &exists) || !exists || index != 0) return 10;
    if (SLOT(string_at, names, 8)(names, 0, text, 4) != 0x8007007au ||
        SLOT(string_at, names, 8)(names, 0, text, 64) || !same(text, W("Helvetica"))) return 11;
    RELEASE(names);

    // Font face metrics, glyph indices and design metrics.
    int present = 0;
    if (SLOT(has, font, 12)(font, 'A', &present) || !present) return 12;
    if (SLOT(out, font, 13)(font, &face) || !face) return 13;
    if (SLOT(query, face, 0)(face, &face_id, &other) || RELEASE(other) != 1) return 14;
    font_metrics m = {0};
    SLOT(metrics_out, face, 8)(face, &m);
    if (m.units < 16 || !m.ascent || !m.descent || m.ascent > m.units * 2) return 15;
    static const u32 codes[] = {'A', 'B', 'i'};
    u16 glyphs[3] = {0};
    if (SLOT(indices, face, 11)(face, codes, 3, glyphs) || !glyphs[0] || !glyphs[1] || glyphs[0] == glyphs[1]) return 16;
    glyph_metrics gm[3];
    if (SLOT(design, face, 10)(face, glyphs, 3, gm, 0) || !gm[0].advance || gm[0].advance > m.units * 2 ||
        gm[2].advance >= gm[0].advance) return 17;
    const void* data = (const void*)1;
    u32 bytes = 1;
    void* context = (void*)1;
    exists = 1;
    if (SLOT(table, face, 12)(face, 0x66796c67, &data, &bytes, &context, &exists) || exists || data || bytes)
        return 18; // 'glyf' stays on the host
    // 'cmap' and 'hmtx' describe the face in agreement with its methods.
    if (SLOT(table, face, 12)(face, 0x70616d63, &data, &bytes, &context, &exists) || !exists || !data) return 18;
    if (mapped(data, 'A') != glyphs[0] || mapped(data, 'B') != glyphs[1] || mapped(data, 0xe123)) return 18;
    if (SLOT(table, face, 12)(face, 0x78746d68, &data, &bytes, &context, &exists) || !exists || bytes < 4u * glyphs[0] + 4) return 18;
    if (word((const u8*)data + 4 * glyphs[0]) != gm[0].advance) return 18;

    // The system collection finds the family by name.
    if (SLOT(out2, factory, 3)(factory, &collection, 0) || !collection) return 19;
    if (!SLOT(get, collection, 3)(collection)) return 20;
    if (SLOT(find, collection, 5)(collection, W("helvetica"), &index, &exists) || !exists) return 21;
    if (SLOT(find, collection, 5)(collection, W("No Such Family 1234"), &index, &exists) || exists ||
        index != 0xffffffffu) return 22;

    // A face from the font selected into a DC.
    handle dc = CreateCompatibleDC(0);
    copy(lf.face, W("Helvetica"));
    lf.height = -20;
    lf.weight = 400;
    handle gdi_font = CreateFontIndirectW(&lf);
    handle old_font = SelectObject(dc, gdi_font);
    handle dc_face = 0;
    if (SLOT(from_dc, interop, 6)(interop, dc, &dc_face) || !dc_face) return 23;
    logfont from_face = {0};
    if (SLOT(to_logfont, interop, 5)(interop, dc_face, &from_face, 0) || !same(from_face.face, W("Helvetica")))
        return 24;

    // A bitmap render target draws a glyph run into its memory DC.
    handle target = 0, params = 0;
    if (SLOT(make_target, interop, 7)(interop, dc, 64, 32, &target) || !target) return 25;
    handle memory = (handle)SLOT(get_handle, target, 4)(target);
    int size[2] = {0, 0};
    if (!memory || SLOT(size_out, target, 9)(target, size) || size[0] != 64 || size[1] != 32) return 26;
    if (SLOT(out, factory, 10)(factory, &params) || !params) return 27;
    PatBlt(memory, 0, 0, 64, 32, 0x00ff0062); // WHITENESS
    glyph_run run = {dc_face, 20, 2, glyphs, 0, 0, 0, 0};
    rect box = {0, 0, 0, 0};
    if (SLOT(draw, target, 3)(target, 4, 24, 0, &run, params, 0x0000ff, &box)) return 28;
    if (box.right <= box.left || box.bottom <= box.top || box.left > 10 || box.bottom < 20) return 29;
    int ink = 0;
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 64; ++x) {
            const u32 c = GetPixel(memory, x, y);
            if ((c & 0xff) > 0xc0 && ((c >> 8) & 0xff) < 0x40 && (c >> 16) < 0x40) ++ink;
        }
    if (ink < 10) return 30;
    if (GetPixel(memory, 62, 2) != 0xffffff) return 31;

    RELEASE(params);
    RELEASE(target);
    RELEASE(dc_face);
    SelectObject(dc, old_font);
    DeleteObject(gdi_font);
    DeleteDC(dc);
    RELEASE(collection);
    RELEASE(face);
    RELEASE(family);
    RELEASE(font);
    RELEASE(interop);
    RELEASE(factory);
    return PRINT("GUI DirectWrite interop OK\n") ? 0 : 32;
}
