// DirectWrite with a font the program supplies: a file loader and a
// collection loader of its own, the in-memory loader, a font set, outlines,
// measured text, rasterised glyphs, and Direct2D runs with drawing effects.
// The font's boxes make every expected value exact.
#include "api.h"
#include "testfont.h"
int _fltused;

typedef struct { u32 first; u16 second, third; u8 rest[8]; } guid;
typedef struct { float x, y; } pair;
typedef struct { int left, top, right, bottom; } rect;
typedef struct { float r, g, b, a; } color;
typedef struct { u32 type, format, alpha; float x, y; u32 usage, level; } properties;
typedef struct { u32 size; int width, height; u16 planes, depth; u32 compression, length; int xres, yres; u32 colors, important; } header;
typedef struct { handle face; float em; u32 count; const u16* glyphs; const float* advances; const pair* offsets;
                 int sideways; u32 bidi; } glyph_run;
typedef struct { int left; u32 advance; int right, top; u32 advance_height; int bottom, origin_y; } glyph_metrics;
typedef struct { float left, top, width, trailing, height, layout_width, layout_height; u32 depth, lines; } text_metrics;
typedef struct { u32 length, trailing, newline; float height, baseline; int trimmed; } line_metrics;
typedef struct { u32 start, length; } range;

IMPORT u32 DWriteCreateFactory(u32, const guid*, handle*);
IMPORT u32 D2D1CreateFactory(u32, const guid*, const u32*, handle*);
IMPORT handle CreateCompatibleDC(handle);
IMPORT handle CreateDIBSection(handle, const header*, u32, void**, handle, u32);
IMPORT handle SelectObject(handle, handle);

static const guid factory5 = {0x958db99a, 0xbe2a, 0x4f09, {0xaf, 0x7d, 0x65, 0x18, 0x98, 0x03, 0xd1, 0xd3}};
static const guid d2d_id = {0x06152247, 0x6f50, 0x465a, {0x92, 0x45, 0x11, 0x8b, 0xfd, 0x3b, 0x60, 0x07}};

typedef u32 (*call0)(handle);
typedef u32 (*call1)(handle, const void*);
typedef u32 (*call2)(handle, const void*, const void*);
typedef u32 (*word1)(handle, u32);
typedef u32 (*word_out)(handle, u32, void*);
typedef u32 (*key_file)(handle, const void*, u32, handle, handle*);
typedef u32 (*key_collection)(handle, handle, const void*, u32, handle*);
typedef u32 (*memory_file)(handle, handle, const void*, u32, handle, handle*);
typedef u32 (*make_face)(handle, u32, u32, const handle*, u32, u32, handle*);
typedef u32 (*analyze)(handle, int*, u32*, u32*, u32*);
typedef u32 (*glyphs_of)(handle, const u32*, u32, u16*);
typedef u32 (*design_of)(handle, const u16*, u32, glyph_metrics*, int);
typedef u32 (*table_of)(handle, u32, const void**, u32*, void**, int*);
typedef u32 (*outline_of)(handle, float, const u16*, const float*, const pair*, u32, int, int, handle);
typedef u32 (*find_family)(handle, const u16*, u32*, int*);
typedef u32 (*first_font)(handle, u32, u32, u32, handle*);
typedef u32 (*make_format)(handle, const u16*, handle, u32, u32, u32, float, const u16*, handle*);
typedef u32 (*make_layout)(handle, const u16*, u32, handle, float, float, handle*);
typedef u32 (*lines_of)(handle, line_metrics*, u32, u32*);
typedef u32 (*hit)(handle, float, float, int*, int*, void*);
typedef u32 (*set_effect)(handle, handle, range);
typedef u32 (*analysis_of)(handle, const glyph_run*, float, const void*, u32, u32, float, float, handle*);
typedef u32 (*texture_of)(handle, u32, const rect*, u8*, u32);
typedef u32 (*origins_of)(handle, const glyph_run*, pair, pair*);
typedef u32 (*measured_origins)(handle, const glyph_run*, u32, pair, const float*, pair*);
typedef u32 (*reference)(handle, handle, u32, u32, handle*);
typedef u32 (*reference_axes)(handle, u32, handle*);
typedef u32 (*bind_dc)(handle, handle, const rect*);
typedef u32 (*make_brush)(handle, const color*, const void*, handle*);
typedef void (*act)(handle);
typedef void (*act1)(handle, const void*);
typedef u32 (*finish)(handle, u64*, u64*);
typedef void (*draw_layout)(handle, pair, handle, handle, u32);
typedef void (*draw_run)(handle, pair, const glyph_run*, handle, u32);
#define SLOT(kind, obj, i) ((kind)(*(void***)(obj))[i])
#define RELEASE(obj) SLOT(call0, obj, 2)(obj)

static u8 font[2][2048];
static u32 font_size[2];

// One reference-counted object per role; the counts prove that the runtime
// gives back whatever it takes.
typedef struct { void* const* methods; int refs; u32 state; } object;
static u32 query(object* o, const guid* id, object** out) { (void)id; ++o->refs; *out = o; return 0; }
static u32 add_ref(object* o) { return ++o->refs; }
static u32 release(object* o) { return --o->refs; }

static u32 fragments, last_error_seen;
static u32 read_fragment(object* o, const void** start, u64 at, u64 size, void** context) {
    const u32 i = o->state;
    if (at > font_size[i] || size > font_size[i] - at) { *start = 0; *context = 0; return 0x80004005u; }
    ++fragments;
    *start = font[i] + at;
    *context = (void*)(u64)(0x1000 + at);
    return 0;
}
static void release_fragment(object* o, void* context) { (void)o; if ((u64)context < 0x1000) last_error_seen = 1; --fragments; }
static u32 file_size(object* o, u64* size) { *size = font_size[o->state]; return 0; }
static u32 write_time(object* o, u64* time) { (void)o; *time = 1; return 0; }
static void* const stream_methods[] = {query, add_ref, release, read_fragment, release_fragment, file_size, write_time};
static object streams[2] = {{stream_methods, 0, 0}, {stream_methods, 0, 1}};

static u32 open_stream(object* o, const u32* key, u32 size, object** out) {
    (void)o;
    *out = 0;
    if (size != 4 || *key > 1) return 0x80004005u;
    ++streams[*key].refs;
    *out = &streams[*key];
    return 0;
}
static void* const loader_methods[] = {query, add_ref, release, open_stream};
static object loader = {loader_methods, 1, 0};

static handle factory;
static u32 advance_file(object* o, int* more) { *more = o->state < 2; ++o->state; return 0; }
static u32 current_file(object* o, handle* out) {
    const u32 key = o->state - 1;
    return SLOT(key_file, factory, 8)(factory, &key, 4, &loader, out);
}
static void* const enumerator_methods[] = {query, add_ref, release, advance_file, current_file};
static object enumerator = {enumerator_methods, 0, 0};
static u32 enumerate(object* o, handle owner, const u32* key, u32 size, object** out) {
    (void)o; (void)owner;
    *out = 0;
    if (size != 4 || *key != 0x1234) return 0x80004005u;
    enumerator.state = 0;
    ++enumerator.refs;
    *out = &enumerator;
    return 0;
}
static void* const collection_methods[] = {query, add_ref, release, enumerate};
static object collection_loader = {collection_methods, 1, 0};

// Collects the extent of an outline and its figures.
static float low_x, low_y, high_x, high_y;
static u32 figures, segments;
static void extend(pair p) {
    if (p.x < low_x) low_x = p.x;
    if (p.x > high_x) high_x = p.x;
    if (p.y < low_y) low_y = p.y;
    if (p.y > high_y) high_y = p.y;
}
static void sink_mode(object* o, u32 mode) { (void)o; (void)mode; }
static void sink_begin(object* o, pair p, u32 kind) { (void)o; (void)kind; ++figures; extend(p); }
static void sink_points(object* o, const pair* p, u32 n) { (void)o; while (n--) { ++segments; extend(*p++); } }
static void sink_end(object* o, u32 kind) { (void)o; (void)kind; }
static u32 sink_close(object* o) { (void)o; return 0; }
static void* const sink_methods[] = {query, add_ref, release, sink_mode, sink_mode, sink_begin, sink_points, sink_points, sink_end, sink_close};
static object sink = {sink_methods, 1, 0};
static int extent(float a, float b, float c, float d) { return low_x == a && low_y == b && high_x == c && high_y == d; }
static u32 trace(handle face, const u16* glyphs, u32 n, int sideways, int rtl) {
    low_x = low_y = 1e9f;
    high_x = high_y = -1e9f;
    figures = segments = 0;
    return SLOT(outline_of, face, 14)(face, 100, glyphs, 0, 0, n, sideways, rtl, &sink);
}
static int near(float a, float b) { return a - b < .01f && b - a < .01f; }

static const u16 A = 2, B = 3;
static u32* pixels;
enum { WIDE = 96, HIGH = 64 };
static u32 at(int x, int y) { return pixels[y * WIDE + x] & 0xffffff; }

static int faces(handle* regular) {
    u32 key = 0, kind = 0, face_kind = 0, count = 0;
    int supported = 0;
    handle file = 0, bad = 0, face = 0;
    if (SLOT(key_file, factory, 8)(factory, &key, 4, &loader, &file) != 0x80070057u || file) return 1;
    if (SLOT(call1, factory, 13)(factory, &loader) || SLOT(call1, factory, 13)(factory, &loader) != 0x88985006u) return 2;
    if (SLOT(key_file, factory, 8)(factory, &key, 4, &loader, &file) || !file) return 3;
    if (SLOT(analyze, file, 5)(file, &supported, &kind, &face_kind, &count) || !supported || kind != 2 || face_kind != 1 || count != 1) return 4;
    if (SLOT(make_face, factory, 9)(factory, 1, 1, &file, 0, 0, &face) || !face) return 5;
    if (SLOT(make_face, factory, 9)(factory, 0, 1, &file, 0, 0, &bad) != 0x88985000u && !bad) return 6;
    if (bad) RELEASE(bad);
    RELEASE(file);

    static const u32 text[4] = {'A', 'B', 0x20ac, 'z'};
    u16 glyphs[4];
    glyph_metrics m[2];
    if (SLOT(call0, face, 9)(face) != 5 || SLOT(glyphs_of, face, 11)(face, text, 4, glyphs) ||
        glyphs[0] != 2 || glyphs[1] != 3 || glyphs[2] != 4 || glyphs[3] != 0) return 7;
    if (SLOT(design_of, face, 10)(face, glyphs, 2, m, 0) || m[0].advance != 1000 || m[0].left != 100 || m[0].right != 100 ||
        m[1].advance != 500 || m[1].left || m[1].right) return 8;
    // The program's own tables are the program's to read.
    const void* table = 0;
    void* context = 0;
    u32 size = 0;
    int exists = 0;
    if (SLOT(table_of, face, 12)(face, 0x64616568, &table, &size, &context, &exists) || !exists || size != 54 ||
        ((const u8*)table)[18] != 3 || ((const u8*)table)[19] != 0xe8) return 9;
    SLOT(act1, face, 13)(face, context);

    if (trace(face, &A, 1, 0, 0) || figures != 1 || !extent(10, -80, 90, 0)) return 10;
    u16 both[2] = {2, 3};
    if (trace(face, both, 2, 0, 0) || figures != 2 || !extent(10, -80, 150, 0)) return 11;
    if (trace(face, both, 2, 0, 1) || figures != 2 || !extent(-150, -80, -10, 0)) return 12;
    // Sideways glyphs lie on their left side.
    if (trace(face, &A, 1, 1, 0) || figures != 1 || !near(high_x - low_x, 80) || !near(high_y - low_y, 80)) return 13;
    if (trace(face, &B, 1, 1, 0) || !near(high_x - low_x, 40) || !near(high_y - low_y, 50)) return 14;
    *regular = face;
    return 0;
}

static int origins(handle face) {
    static const float advances[2] = {10, 20};
    static const pair offsets[2] = {{1, 2}, {0, -3}};
    const u16 glyphs[2] = {2, 3};
    glyph_run run = {face, 10, 2, glyphs, advances, offsets, 0, 0};
    pair out[2] = {{0, 0}, {0, 0}};
    const pair from = {100, 50};
    if (SLOT(origins_of, factory, 41)(factory, &run, from, out) || out[0].x != 101 || out[0].y != 48 ||
        out[1].x != 110 || out[1].y != 53) return 20;
    out[0].x = out[1].x = 0;
    if (SLOT(measured_origins, factory, 42)(factory, &run, 0, from, 0, out) || out[0].x != 101 || out[1].x != 110) return 21;

    // 'A' at ten units an em: the box from 1 to 9 and up 8.
    run.count = 1;
    run.offsets = 0;
    handle analysis = 0;
    rect box = {0, 0, 0, 0};
    u8 alpha[64];
    if (SLOT(analysis_of, factory, 23)(factory, &run, 1, 0, 1, 0, 5, 20, &analysis) || !analysis) return 22;
    if (SLOT(word_out, analysis, 3)(analysis, 0, &box) || box.left != 6 || box.right != 14 || box.top != 12 || box.bottom != 20) return 23;
    if (SLOT(texture_of, analysis, 4)(analysis, 0, &box, alpha, 63) != 0x8007007au ||
        SLOT(texture_of, analysis, 4)(analysis, 0, &box, alpha, 64)) return 24;
    for (int i = 0; i < 64; ++i) if (alpha[i] != 255) return 25;
    RELEASE(analysis);
    return 0;
}

static int text(handle collection, handle target, handle red, handle green, handle face) {
    handle format = 0, layout = 0;
    if (SLOT(make_format, factory, 15)(factory, W("Transmute Test"), collection, 400, 0, 5, 20, W("en-us"), &format)) return 40;
    if (SLOT(make_layout, factory, 18)(factory, W("AB B AB"), 7, format, 65, 100, &layout)) return 41;
    text_metrics m = {0};
    line_metrics lines[3];
    u32 count = 0;
    // A 20, B 10, space 5: "AB B " is 50 wide and "AB" 30, on lines of 20.
    if (SLOT(call1, layout, 60)(layout, &m) || m.width != 45 || m.trailing != 50 || m.height != 40 || m.lines != 2) return 42;
    if (SLOT(lines_of, layout, 59)(layout, lines, 3, &count) || count != 2 || lines[0].length != 5 || lines[0].trailing != 1 ||
        lines[0].height != 20 || lines[0].baseline != 16 || lines[1].length != 2) return 43;
    int trailing = 9, inside = 9;
    u32 where[9];
    if (SLOT(hit, layout, 64)(layout, 29, 5, &trailing, &inside, where) || where[0] != 1 || !trailing || !inside) return 44;

    // The brush of a drawing effect replaces the default one.
    SLOT(act, target, 48)(target);
    const color black = {0, 0, 0, 1};
    SLOT(act1, target, 47)(target, &black);
    if (SLOT(set_effect, layout, 38)(layout, green, (range){1, 1})) return 45;
    SLOT(draw_layout, target, 28)(target, (pair){4, 4}, layout, red, 0);
    const u16 b = B;
    glyph_run run = {face, 20, 1, &b, 0, 0, 0, 0};
    SLOT(draw_run, target, 29)(target, (pair){80, 40}, &run, green, 0);
    run.bidi = 1;
    SLOT(draw_run, target, 29)(target, (pair){80, 60}, &run, red, 0);
    if (SLOT(finish, target, 49)(target, 0, 0)) return 46;
    // 'A' covers 6 to 22 by 4 to 20, the 'B' after it 24 to 34 by 12 to 20.
    if (at(6, 4) != 0xff0000 || at(21, 19) != 0xff0000 || at(5, 10) || at(22, 10) || at(10, 3) || at(10, 20)) return 47;
    if (at(24, 12) != 0xff00 || at(33, 19) != 0xff00 || at(30, 11) || at(34, 15)) return 48;
    if (at(39, 12) != 0xff0000 || at(48, 19) != 0xff0000 || at(49, 15) || at(6, 24) != 0xff0000) return 49;
    if (at(80, 32) != 0xff00 || at(89, 39) != 0xff00 || at(79, 35) || at(90, 35)) return 50;
    if (at(70, 52) != 0xff0000 || at(79, 59) != 0xff0000 || at(69, 55) || at(80, 55)) return 51;
    RELEASE(layout);
    RELEASE(format);
    return 0;
}

int entry(void) {
    for (int i = 0; i < 2; ++i) font_size[i] = make_test_font(font[i], i);
    if (DWriteCreateFactory(1, &factory5, &factory) || !factory) return 100;
    handle face = 0, collection = 0, family = 0, chosen = 0;
    int code = faces(&face);
    if (code) return code;
    if ((code = origins(face))) return code;

    // Both faces of the family arrive through the collection loader.
    u32 key = 0x1234, index = 9;
    int exists = 0;
    if (SLOT(key_collection, factory, 4)(factory, &collection_loader, &key, 4, &collection) != 0x80070057u || collection) return 30;
    if (SLOT(call1, factory, 5)(factory, &collection_loader)) return 31;
    if (SLOT(key_collection, factory, 4)(factory, &collection_loader, &key, 4, &collection) || !collection || enumerator.refs) return 32;
    if (SLOT(call0, collection, 3)(collection) != 1 ||
        SLOT(find_family, collection, 5)(collection, W("transmute test"), &index, &exists) || !exists || index ||
        SLOT(word_out, collection, 4)(collection, 0, &family) ||
        SLOT(first_font, family, 7)(family, 800, 5, 0, &chosen) || SLOT(call0, chosen, 4)(chosen) != 700 ||
        SLOT(call0, chosen, 10)(chosen)) return 33; // a real bold, not a simulated one
    RELEASE(chosen);
    RELEASE(family);

    // A font set of one file, made a collection.
    handle builder = 0, set = 0, file = 0, from_set = 0, face_reference = 0, again = 0;
    key = 0;
    if (SLOT(key_file, factory, 8)(factory, &key, 4, &loader, &file) || SLOT(call1, factory, 43)(factory, &builder) ||
        SLOT(call1, builder, 7)(builder, file) || SLOT(call1, builder, 6)(builder, &set) || SLOT(call0, set, 3)(set) != 1 ||
        SLOT(call2, factory, 37)(factory, set, &from_set) || SLOT(call0, from_set, 3)(from_set) != 1) return 34;
    if (SLOT(reference, factory, 34)(factory, file, 0, 0, &face_reference) ||
        SLOT(call1, face_reference, 3)(face_reference, &again) || SLOT(call0, again, 9)(again) != 5) return 35;
    RELEASE(again); RELEASE(face_reference); RELEASE(from_set); RELEASE(set); RELEASE(builder); RELEASE(file);

    // The in-memory loader copies the data, or keeps its owner.
    handle memory = 0, one = 0, two = 0;
    object owner = {loader_methods, 1, 0};
    if (SLOT(call1, factory, 44)(factory, &memory) || SLOT(call1, factory, 13)(factory, memory)) return 36;
    static u8 copy[2048];
    for (u32 i = 0; i < font_size[1]; ++i) copy[i] = font[1][i];
    if (SLOT(memory_file, memory, 4)(memory, factory, copy, font_size[1], 0, &one) || !one) return 37;
    for (u32 i = 0; i < font_size[1]; ++i) copy[i] = 0;
    if (SLOT(memory_file, memory, 4)(memory, factory, font[0], font_size[0], &owner, &two) || !two || owner.refs != 2 ||
        SLOT(call0, memory, 5)(memory) != 2) return 38;
    if (SLOT(make_face, factory, 9)(factory, 1, 1, &one, 0, 0, &again) || SLOT(call0, again, 9)(again) != 5) return 39;
    RELEASE(again); RELEASE(one); RELEASE(two);

    static const header dib = {40, WIDE, -HIGH, 1, 32};
    static const properties props = {0, 87, 3, 0, 0, 0, 0};
    static const color red_value = {1, 0, 0, 1}, green_value = {0, 1, 0, 1};
    static const rect area = {0, 0, WIDE, HIGH};
    handle d2d = 0, target = 0, red = 0, green = 0, dc = CreateCompatibleDC(0);
    SelectObject(dc, CreateDIBSection(dc, &dib, 0, (void**)&pixels, 0, 0));
    if (D2D1CreateFactory(0, &d2d_id, 0, &d2d) || SLOT(call2, d2d, 16)(d2d, &props, &target) ||
        SLOT(bind_dc, target, 57)(target, dc, &area) || SLOT(make_brush, target, 8)(target, &red_value, 0, &red) ||
        SLOT(make_brush, target, 8)(target, &green_value, 0, &green)) return 60;
    SLOT(word1, target, 34)(target, 3); // aliased text has exact edges
    if ((code = text(collection, target, red, green, face))) return code;
    if (RELEASE(green) || RELEASE(red) || RELEASE(target) || RELEASE(d2d)) return 61;

    RELEASE(collection);
    RELEASE(face);
    if (SLOT(call1, factory, 14)(factory, &loader) || SLOT(call1, factory, 6)(factory, &collection_loader) ||
        SLOT(call1, factory, 14)(factory, memory) || RELEASE(memory)) return 62;
    if (RELEASE(factory)) return 63;
    if (loader.refs != 1 || collection_loader.refs != 1 || streams[0].refs || streams[1].refs || owner.refs != 1 ||
        fragments || last_error_seen || sink.refs != 1) return 64;
    return PRINT("GUI guest fonts OK\n") ? 0 : 65;
}
