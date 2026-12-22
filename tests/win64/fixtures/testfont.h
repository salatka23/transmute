#pragma once
// A TrueType font built at run time, so that no font file has to be shipped
// with the tests. Family "Transmute Test", 1000 units an em, ascent 800,
// descent 200, line gap 0. Glyphs: 0 .notdef (advance 500, empty), 1 space
// (advance 250), 2 'A' (advance 1000, the box 100,0 to 900,800), 3 'B'
// (advance 500, the box 0,0 to 500,400), 4 U+20AC (advance 750, a triangle
// 0,0 / 700,0 / 0,700).
typedef struct { u8 *start, *at; } font_writer;
static void font_8(font_writer* w, u32 v) { *w->at++ = (u8)v; }
static void font_16(font_writer* w, u32 v) { font_8(w, v >> 8); font_8(w, v); }
static void font_32(font_writer* w, u32 v) { font_16(w, v >> 16); font_16(w, v); }
static void font_pad(font_writer* w) { while ((w->at - w->start) & 3) font_8(w, 0); }

static void font_contour(font_writer* w, const short (*p)[2], int n, u16* loca, int glyph) {
    int left = p[0][0], right = left, low = p[0][1], high = low, x = 0, y = 0;
    for (int i = 1; i < n; ++i) {
        if (p[i][0] < left) left = p[i][0];
        if (p[i][0] > right) right = p[i][0];
        if (p[i][1] < low) low = p[i][1];
        if (p[i][1] > high) high = p[i][1];
    }
    font_16(w, 1); font_16(w, left); font_16(w, low); font_16(w, right); font_16(w, high);
    font_16(w, n - 1); font_16(w, 0);
    for (int i = 0; i < n; ++i) font_8(w, 1); // on the curve, 16-bit deltas
    for (int i = 0; i < n; ++i) { font_16(w, p[i][0] - x); x = p[i][0]; }
    for (int i = 0; i < n; ++i) { font_16(w, p[i][1] - y); y = p[i][1]; }
    font_pad(w);
    loca[glyph + 1] = (u16)(w->at - w->start);
}

// Writes the font and returns its size; `out` needs 2048 bytes. `bold` makes
// a second face of the family.
static u32 make_test_font(u8* out, int bold) {
    enum { tables = 10 };
    static const char tags[tables][5] = {"OS/2","cmap","glyf","head","hhea","hmtx","loca","maxp","name","post"};
    static const short box_a[4][2] = {{100,0},{100,800},{900,800},{900,0}}, box_b[4][2] = {{0,0},{0,400},{500,400},{500,0}},
                       euro[3][2] = {{0,0},{0,700},{700,0}};
    static const u16 advances[5] = {500,250,1000,500,750}, bearings[5] = {0,0,100,0,0};
    u32 offset[tables], size[tables];
    u16 loca[6] = {0};
    font_writer w = {out, out + 12 + 16 * tables};
    for (int t = 0; t < tables; ++t) {
        u8* start = w.at;
        offset[t] = (u32)(start - out);
        switch (t) {
        case 0:
            font_16(&w,4); font_16(&w,600); font_16(&w,bold ? 700 : 400); font_16(&w,5); font_16(&w,0);
            for (int i = 0; i < 10; ++i) font_16(&w,100);  // sub/superscript, strikeout
            font_16(&w,0);
            font_8(&w,2); font_8(&w,11); for (int i = 0; i < 8; ++i) font_8(&w,0); // PANOSE: sans serif text
            font_32(&w,1); font_32(&w,0); font_32(&w,0); font_32(&w,0);
            font_32(&w,0x54534d54); font_16(&w,bold ? 0x20 : 0x40); font_16(&w,0x20); font_16(&w,0x20ac);
            font_16(&w,800); font_16(&w,(u32)-200); font_16(&w,0); font_16(&w,800); font_16(&w,200);
            font_32(&w,1); font_32(&w,0); font_16(&w,400); font_16(&w,800); font_16(&w,0); font_16(&w,0x20); font_16(&w,0);
            break;
        case 1: // format 4: U+0020, U+0041 to U+0042, U+20AC
            font_16(&w,0); font_16(&w,1); font_16(&w,3); font_16(&w,1); font_32(&w,12);
            font_16(&w,4); font_16(&w,16 + 8 * 4); font_16(&w,0); font_16(&w,8); font_16(&w,8); font_16(&w,2); font_16(&w,0);
            font_16(&w,0x20); font_16(&w,0x42); font_16(&w,0x20ac); font_16(&w,0xffff); font_16(&w,0);
            font_16(&w,0x20); font_16(&w,0x41); font_16(&w,0x20ac); font_16(&w,0xffff);
            font_16(&w,1 - 0x20); font_16(&w,2 - 0x41); font_16(&w,4 - 0x20ac); font_16(&w,1);
            for (int i = 0; i < 4; ++i) font_16(&w,0);
            break;
        case 2: {
            font_writer g = {w.at, w.at};
            font_contour(&g, box_a, 4, loca, 2); font_contour(&g, box_b, 4, loca, 3); font_contour(&g, euro, 3, loca, 4);
            w.at = g.at;
            break;
        }
        case 3:
            font_32(&w,0x10000); font_32(&w,0x10000); font_32(&w,0); font_32(&w,0x5f0f3cf5); font_16(&w,3); font_16(&w,1000);
            for (int i = 0; i < 4; ++i) font_32(&w,0);
            font_16(&w,0); font_16(&w,0); font_16(&w,900); font_16(&w,800); font_16(&w,bold ? 1 : 0); font_16(&w,8); font_16(&w,2); font_16(&w,0); font_16(&w,0);
            break;
        case 4:
            font_32(&w,0x10000); font_16(&w,800); font_16(&w,(u32)-200); font_16(&w,0); font_16(&w,1000);
            font_16(&w,0); font_16(&w,0); font_16(&w,900); font_16(&w,1);
            for (int i = 0; i < 7; ++i) font_16(&w,0);
            font_16(&w,5);
            break;
        case 5: for (int i = 0; i < 5; ++i) { font_16(&w,advances[i]); font_16(&w,bearings[i]); } break;
        case 6: for (int i = 0; i < 6; ++i) font_16(&w,loca[i] / 2); break;
        case 7:
            font_32(&w,0x10000); font_16(&w,5); font_16(&w,4); font_16(&w,1); font_16(&w,0); font_16(&w,0); font_16(&w,2);
            for (int i = 0; i < 8; ++i) font_16(&w,0);
            break;
        case 8: {
            const char* strings[4] = {"Transmute Test", bold ? "Bold" : "Regular",
                                      bold ? "Transmute Test Bold" : "Transmute Test Regular", bold ? "TransmuteTest-Bold" : "TransmuteTest"};
            static const u16 ids[4] = {1,2,4,6};
            u32 at = 0;
            font_16(&w,0); font_16(&w,4); font_16(&w,6 + 4 * 12);
            for (int i = 0; i < 4; ++i) {
                u32 n = 0;
                while (strings[i][n]) ++n;
                font_16(&w,3); font_16(&w,1); font_16(&w,0x409); font_16(&w,ids[i]); font_16(&w,2 * n); font_16(&w,at);
                at += 2 * n;
            }
            for (int i = 0; i < 4; ++i) for (const char* s = strings[i]; *s; ++s) font_16(&w,(u8)*s);
            break;
        }
        default:
            font_32(&w,0x30000); font_32(&w,0); font_16(&w,(u32)-100); font_16(&w,50);
            for (int i = 0; i < 5; ++i) font_32(&w,0);
        }
        size[t] = (u32)(w.at - start);
        font_pad(&w);
    }
    const u32 total = (u32)(w.at - out);
    font_writer d = {out, out};
    font_32(&d,0x10000); font_16(&d,tables); font_16(&d,128); font_16(&d,3); font_16(&d,16 * tables - 128);
    for (int t = 0; t < tables; ++t) {
        u32 sum = 0;
        for (u32 i = 0; i < size[t]; i += 4) {
            const u8* p = out + offset[t] + i;
            sum += (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
        }
        for (int i = 0; i < 4; ++i) font_8(&d,(u8)tags[t][i]);
        font_32(&d,sum); font_32(&d,offset[t]); font_32(&d,size[t]);
    }
    return total;
}
