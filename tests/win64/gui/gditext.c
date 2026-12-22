#include "api.h"
#include "testfont.h"

// Text through GDI: fonts the program brings itself, family selection,
// spacing, transforms, text in paths and DrawText layout.
typedef struct { int x, y; } point;
typedef struct { int left, top, right, bottom; } rect;
typedef struct { int height, width, escapement, orientation, weight; u8 italic, underline, strike, charset, out, clip, quality, pitch; u16 face[32]; } logfont;
typedef struct { int height, ascent, descent, internal, external, average, maximum, weight, overhang, dx, dy; u16 first, last, fallback, space; u8 italic, underline, strike, pitch, charset; } metrics;
typedef struct { u32 box_x, box_y; point origin; short step_x, step_y; } glyph_metrics;
typedef struct { short fraction, value; } fixed;
typedef struct { fixed m[4]; } mat2;
typedef struct { int a; u32 b; int c; } abc;
typedef struct { float m[6]; } xform;
typedef struct { u32 size; int width, height; u16 planes, bits; u32 compression, image; int px, py; u32 used, important; } header;
IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);
IMPORT handle CreateDIBSection(handle, const void*, u32, void**, handle, u32);
IMPORT handle SelectObject(handle, handle);
IMPORT int DeleteObject(handle);
IMPORT handle GetStockObject(int);
IMPORT handle CreateFontIndirectW(const logfont*);
IMPORT handle CreateFontIndirectA(const void*);
IMPORT int ExtTextOutA(handle, int, int, u32, const rect*, const char*, u32, const int*);
IMPORT int GetTextExtentExPointA(handle, const char*, int, int, int*, int*, point*);
IMPORT int GetTextMetricsW(handle, metrics*);
IMPORT int GetTextFaceW(handle, int, u16*);
IMPORT int GetTextExtentPoint32W(handle, const u16*, int, point*);
IMPORT int GetCharABCWidthsW(handle, u32, u32, abc*);
IMPORT u32 GetGlyphOutlineW(handle, u32, u32, glyph_metrics*, u32, void*, const mat2*);
IMPORT u32 GetFontData(handle, u32, u32, void*, u32);
IMPORT u32 GetGlyphIndicesW(handle, const u16*, int, u16*, u32);
IMPORT int TextOutW(handle, int, int, const u16*, int);
IMPORT int ExtTextOutW(handle, int, int, u32, const rect*, const u16*, u32, const int*);
IMPORT int DrawTextW(handle, const u16*, int, rect*, u32);
IMPORT int SetTextCharacterExtra(handle, int);
IMPORT int SetTextJustification(handle, int, int);
IMPORT int SetMapMode(handle, int);
IMPORT int SetGraphicsMode(handle, int);
IMPORT int SetWorldTransform(handle, const xform*);
IMPORT int BeginPath(handle);
IMPORT int EndPath(handle);
IMPORT int GetPath(handle, point*, u8*, int);
IMPORT int PatBlt(handle, int, int, int, int, u32);
IMPORT u32 SetTextColor(handle, u32);
IMPORT int EnumFontFamiliesExW(handle, const logfont*, int (*)(const logfont*, const metrics*, u32, long long), long long, u32);
IMPORT handle AddFontMemResourceEx(void*, u32, void*, u32*);
IMPORT int RemoveFontMemResourceEx(handle);
IMPORT int AddFontResourceExW(const u16*, u32, void*);
IMPORT int RemoveFontResourceExW(const u16*, u32, void*);

int _fltused;
static u32* pixels;
static handle dc;
static u8 image[2048], copy[2048];
static const u16 family[] = {'T','r','a','n','s','m','u','t','e',' ','T','e','s','t',0};
static int seen;

static int count_faces(const logfont* font, const metrics* tm, u32 type, long long context) {
    (void)tm; (void)context;
    if (type != 4 || font->face[0] != 'T') return 0;
    return ++seen;
}
static int same(const u16* a, const u16* b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}
static handle use(const u16* name, int height, int weight) {
    logfont font = {0};
    font.height = height;
    font.weight = weight;
    font.charset = 1;
    font.quality = 3; // no antialiasing
    for (int i = 0; name[i] && i < 31; ++i) font.face[i] = name[i];
    const handle fresh = CreateFontIndirectW(&font), old = SelectObject(dc, fresh);
    if (old != GetStockObject(13)) DeleteObject(old);
    return fresh;
}
static int installed(void) {
    logfont query = {0};
    query.charset = 1;
    for (int i = 0; family[i]; ++i) query.face[i] = family[i];
    seen = 0;
    EnumFontFamiliesExW(dc, &query, count_faces, 0, 0);
    return seen;
}
static void clear(void) { PatBlt(dc, 0, 0, 200, 200, 0xff0062); }
static int ink(int x, int y) { return pixels[y * 200 + x] == 0; }
static int area(int left, int top, int right, int bottom) {
    int n = 0;
    for (int y = top; y < bottom; ++y) for (int x = left; x < right; ++x) n += ink(x, y);
    return n;
}

static int guest_fonts(void) {
    metrics tm;
    u16 name[32], glyphs[4];
    u32 count = 99;
    const u32 size = make_test_font(image, 0);
    if (AddFontMemResourceEx(image, 0, 0, &count) || AddFontMemResourceEx(copy, 64, 0, &count) || count != 99) return 1;
    const handle added = AddFontMemResourceEx(image, size, 0, &count);
    if (!added || count != 1 || installed()) return 2; // usable but never listed
    use(family, -100, 400);
    if (!GetTextMetricsW(dc, &tm) || tm.height != 100 || tm.ascent != 80 || tm.descent != 20 || tm.average != 60 ||
        tm.internal || tm.weight != 400 || !(tm.pitch & 4)) return 3;
    if (GetTextFaceW(dc, 32, name) != 15 || !same(name, family)) return 4;
    abc widths[2];
    if (!GetCharABCWidthsW(dc, 'A', 'B', widths) || widths[0].a != 10 || widths[0].b != 80 || widths[0].c != 10 ||
        widths[1].a || widths[1].b != 50 || widths[1].c) return 5;
    if (GetGlyphIndicesW(dc, W("AB \x20ac"), 4, glyphs, 0) != 4 || glyphs[0] != 2 || glyphs[1] != 3 || glyphs[2] != 1 || glyphs[3] != 4)
        return 6;
    if (GetFontData(dc, 0, 0, 0, 0) != size || GetFontData(dc, 0, 0, copy, size) != size) return 7;
    for (u32 i = 0; i < size; ++i) if (copy[i] != image[i]) return 7;
    clear();
    TextOutW(dc, 0, 0, W("AB"), 2);
    // The box of 'A' spans 10 to 90 and touches the top; 'B' begins at 100.
    if (!ink(10, 0) || !ink(89, 79) || ink(9, 40) || ink(90, 40) || ink(50, 80) || !ink(100, 40) || !ink(149, 79) || ink(120, 39) ||
        area(0, 0, 200, 200) != 80 * 80 + 50 * 40) return 8;
    glyph_metrics gm;
    static const mat2 identity = {{{0,1},{0,0},{0,0},{0,1}}};
    u8 outline[256];
    if (GetGlyphOutlineW(dc, 'A', 0, &gm, 0, 0, &identity) != 1 || gm.box_x != 80 || gm.box_y != 80 || gm.origin.x != 10 ||
        gm.origin.y != 80 || gm.step_x != 100 || gm.step_y) return 9;
    if (GetGlyphOutlineW(dc, 'B', 2, &gm, sizeof(outline), outline, &identity) != 16 + 4 + 3 * 8 ||
        *(u32*)(outline + 4) != 24) return 10; // one contour of three lines
    if (GetGlyphOutlineW(dc, 'B', 1, &gm, 0, 0, &identity) != 40 * 8) return 11; // 50 pixels in rows of two DWORDs
    if (!RemoveFontMemResourceEx(added) || RemoveFontMemResourceEx(added)) return 12;
    use(family, -100, 400);
    if (!GetTextFaceW(dc, 32, name) || same(name, family)) return 13;
    return 0;
}

static int font_files(void) {
    metrics tm;
    u32 done;
    static const u16* const path = W("C:\\transmute-test.ttf");
    const u32 size = make_test_font(image, 1);
    const handle file = CreateFileW(path, 0x40000000, 0, 0, 2, 0, 0);
    if (!WriteFile(file, image, size, &done, 0) || !CloseHandle(file)) return 20;
    if (AddFontResourceExW(W("C:\\missing.ttf"), 0x10, 0) || GetLastError() != 2) return 21;
    if (AddFontResourceExW(path, 0x10, 0) != 1 || AddFontResourceExW(path, 0x10, 0) != 1 || installed() != 1) return 22;
    use(family, 50, 400); // a cell height; the only face is bold
    if (!GetTextMetricsW(dc, &tm) || tm.height != 50 || tm.weight != 700 || tm.average != 30) return 23;
    if (RemoveFontResourceExW(path, 0, 0) || !RemoveFontResourceExW(path, 0x10, 0) || installed() != 1 ||
        !RemoveFontResourceExW(path, 0x10, 0) || RemoveFontResourceExW(path, 0x10, 0) || installed()) return 24;
    return DeleteFileW(path) ? 0 : 25;
}

static int layout(void) {
    u32 count;
    point size;
    const handle added = AddFontMemResourceEx(image, make_test_font(image, 0), 0, &count);
    use(family, -20, 400);
    // Spacing adds logical units after every character, justification only
    // to the break characters.
    if (SetTextCharacterExtra(dc, 3) || !GetTextExtentPoint32W(dc, W("A A"), 3, &size) || size.x != 45 + 9 || size.y != 20) return 30;
    if (SetTextCharacterExtra(dc, 0) != 3 || !SetTextJustification(dc, 7, 2) || !GetTextExtentPoint32W(dc, W("A A "), 4, &size) ||
        size.x != 50 + 7 || !SetTextJustification(dc, 0, 0)) return 31;
    clear();
    static const int steps[3] = {40, 25, 0};
    const rect clip = {0, 0, 200, 10};
    ExtTextOutW(dc, 0, 0, 4, &clip, W("AAA"), 3, steps);
    if (!ink(2, 5) || !ink(42, 5) || !ink(67, 5) || ink(20, 5) || ink(2, 11) || area(0, 0, 200, 200) != 3 * 16 * 10) return 32;
    static const u16 glyph[1] = {3};
    clear();
    ExtTextOutW(dc, 0, 0, 0x10, 0, glyph, 1, 0); // by glyph index
    if (area(0, 0, 200, 200) != 10 * 8) return 33;

    // The world transform turns and scales text about its own origin.
    if (!SetGraphicsMode(dc, 2)) return 34;
    static const xform turned = {{0, 2, -2, 0, 100, 10}};
    clear();
    if (!SetWorldTransform(dc, &turned) || !GetTextExtentPoint32W(dc, W("A"), 1, &size) || size.x != 20 || size.y != 20) return 35;
    TextOutW(dc, 0, 0, W("B"), 1); // the box 0..10 by 8..16 in text space
    if (!ink(83, 20) || !ink(68, 10) || ink(84, 20) || ink(83, 30) || area(0, 0, 200, 200) != 20 * 16) return 36;
    static const xform plain = {{1, 0, 0, 1, 0, 0}};
    SetWorldTransform(dc, &plain);
    SetGraphicsMode(dc, 1);

    point points[16];
    u8 kinds[16];
    if (!BeginPath(dc) || !TextOutW(dc, 0, 0, W("B"), 1) || !EndPath(dc)) return 37;
    // The opaque cell first, then the outline of the glyph.
    const int n = GetPath(dc, points, kinds, 16);
    if (n < 8 || points[n - 1].y < 8 || points[n - 1].y > 16) return 38;

    rect box = {5, 5, 65, 100};
    const int height = DrawTextW(dc, W("A A A A"), -1, &box, 0x410); // DT_CALCRECT | DT_WORDBREAK
    if (height != 40 || box.right != 5 + 45 || box.bottom != 45) return 39;
    box = (rect){0, 0, 100, 100};
    if (DrawTextW(dc, W("A\nB"), -1, &box, 0x420) != 20 || box.right != 35) return 40; // one line: the break is a space
    box = (rect){0, 0, 100, 60};
    clear();
    if (DrawTextW(dc, W("B"), 1, &box, 0x26) != 40) return 41; // right, vertically centred, single line
    if (!ink(90, 30) || !ink(99, 35) || ink(89, 30) || area(0, 0, 200, 200) != 10 * 8) return 42;
    clear();
    box = (rect){0, 0, 100, 60};
    DrawTextW(dc, W("&B"), 2, &box, 0x20);
    if (area(0, 0, 200, 200) != 10 * 8 + 10 || !ink(0, 17)) return 43; // with the underline of the prefix
    return RemoveFontMemResourceEx(added) ? 0 : 44;
}

static int families(void) {
    metrics tm;
    u16 name[32];
    static const struct { const u16 *ask, *get; } table[] = {
        {W("MS Shell Dlg"), W("MS Shell Dlg")}, {W("Arial"), W("Arial")}, {W("arial"), W("Arial")},
        {W("Times New Roman"), W("Times New Roman")}, {W("Courier New"), W("Courier New")}};
    for (int i = 0; i < 5; ++i) {
        use(table[i].ask, -20, 400);
        if (!GetTextFaceW(dc, 32, name) || !same(name, table[i].get)) return 50 + i;
        if (!GetTextMetricsW(dc, &tm) || tm.height < 20 || tm.height - tm.internal != 20) return 60 + i;
    }
    // A host font can be measured and drawn but its file is not handed out.
    if (GetFontData(dc, 0, 0, 0, 0) != 0xffffffff) return 70;
    logfont query = {0};
    query.charset = 1;
    query.face[0] = 'T'; query.face[1] = 'a'; query.face[2] = 'h'; query.face[3] = 'o'; query.face[4] = 'm'; query.face[5] = 'a';
    seen = 0;
    EnumFontFamiliesExW(dc, &query, count_faces, 0, 0);
    return seen >= 2 ? 0 : 71;
}

// Bytes of another code page are not UTF-8. They show the replacement
// character and measure like it.
static int foreign_bytes(void) {
    static const char text[] = "a\xa9z\xe4";
    static const u16 shown[] = {'a', 0xfffd, 'z', 0xfffd};
    int ends[4] = {0};
    point size = {0}, same_size = {0};
    if (!GetTextExtentExPointA(dc, text, 4, 0, 0, ends, &size) || !GetTextExtentPoint32W(dc, shown, 4, &same_size)) return 80;
    if (size.x != same_size.x || ends[0] >= ends[1] || ends[1] >= ends[2] || ends[2] >= ends[3] || ends[3] != size.x) return 81;
    if (!ExtTextOutA(dc, 0, 0, 0, 0, text, 4, 0)) return 82;
    struct { int numbers[5]; u8 bytes[8]; char face[32]; } font = {{-20, 0, 0, 0, 400}, {0}, "\xcb\xce\xcc\xe5"}; // SimSun in code page 936
    const handle made = CreateFontIndirectA(&font);
    return made && DeleteObject(made) ? 0 : 83;
}

int entry(void) {
    header info = {40, 200, -200, 1, 32, 0, 0, 0, 0, 0, 0};
    dc = CreateCompatibleDC(0);
    const handle bitmap = CreateDIBSection(dc, &info, 0, (void**)&pixels, 0, 0), old = SelectObject(dc, bitmap);
    if (!old) return 100;
    SetTextColor(dc, 0);
    int bad = guest_fonts();
    if (!bad) bad = font_files();
    if (!bad) bad = layout();
    if (!bad) bad = families();
    if (!bad) bad = foreign_bytes();
    if (bad) return bad;
    DeleteObject(SelectObject(dc, GetStockObject(13)));
    SelectObject(dc, old);
    if (!DeleteObject(bitmap) || !DeleteDC(dc)) return 101;
    return PRINT("GUI fonts and text layout OK\n") ? 0 : 102;
}
