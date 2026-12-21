// Enhanced and Windows metafiles recorded from DC drawing: headers and
// descriptions, byte round trips, playback scaled to a rectangle, record
// enumeration and conversion between the two formats.
#include "api.h"

typedef struct { int left, top, right, bottom; } rect;
typedef struct { u32 size; int width, height; u16 planes, depth; u32 compression, image_size; int xres, yres; u32 used, important; } bitmap_header;
typedef struct {
    u32 type, size; rect bounds, frame; u32 signature, version, bytes, records; u16 handles, reserved;
    u32 description_count, description_offset, palette_entries; int device[2], millimeters[2];
    u32 pixel_format_size, pixel_format_offset, opengl; int micrometers[2];
} emf_header;

IMPORT handle CreateEnhMetaFileW(handle, const u16*, const rect*, const u16*);
IMPORT handle CloseEnhMetaFile(handle);
IMPORT int DeleteEnhMetaFile(handle);
IMPORT u32 GetEnhMetaFileHeader(handle, u32, emf_header*);
IMPORT u32 GetEnhMetaFileBits(handle, u32, u8*);
IMPORT handle SetEnhMetaFileBits(u32, const u8*);
IMPORT u32 GetEnhMetaFileDescriptionW(handle, u32, u16*);
IMPORT u32 GetEnhMetaFilePaletteEntries(handle, u32, void*);
IMPORT handle CopyEnhMetaFileW(handle, const u16*);
IMPORT handle GetEnhMetaFileW(const u16*);
IMPORT int PlayEnhMetaFile(handle, handle, const rect*);
IMPORT int EnumEnhMetaFile(handle, handle, void*, void*, const rect*);
IMPORT int PlayEnhMetaFileRecord(handle, void*, const void*, u32);
IMPORT u32 GetWinMetaFileBits(handle, u32, u8*, int, handle);
IMPORT handle SetWinMetaFileBits(u32, const u8*, handle, const void*);
IMPORT handle CreateMetaFileW(const u16*);
IMPORT handle CloseMetaFile(handle);
IMPORT int DeleteMetaFile(handle);
IMPORT u32 GetMetaFileBitsEx(handle, u32, u8*);
IMPORT handle SetMetaFileBitsEx(u32, const u8*);
IMPORT handle CopyMetaFileW(handle, const u16*);
IMPORT int PlayMetaFile(handle, handle);
IMPORT u32 GetObjectType(handle);
IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);
IMPORT handle CreateDIBSection(handle, const bitmap_header*, u32, void**, handle, u32);
IMPORT handle SelectObject(handle, handle);
IMPORT int DeleteObject(handle);
IMPORT u32 GetPixel(handle, int, int);
IMPORT int PatBlt(handle, int, int, int, int, u32);
IMPORT handle CreateSolidBrush(u32);

#define PATCOPY 0x00f00021
#define WHITENESS 0x00ff0062
#define RED 0x0000ff

static u8 storage[300000], other[300000];
static int records, played;
static int __stdcall each(handle dc, void *table, const u32 *record, int handles, void *data) {
    (void)data;
    ++records;
    if (record[0] == 81) ++played; // EMR_STRETCHDIBITS
    return PlayEnhMetaFileRecord(dc, table, record, (u32)handles);
}

static const u16 description[] = {'A', 'p', 'p', 0, 'P', 'i', 'c', 0, 0};
static const u16 file_name[] = {'x', '.', 'e', 'm', 'f', 0};

int entry(void) {
    bitmap_header header = {sizeof(header), 100, -100, 1, 32, 0, 0, 0, 0, 0, 0};
    void *bits;
    handle screen = CreateCompatibleDC(0), canvas = CreateDIBSection(0, &header, 0, &bits, 0, 0);
    if (!screen || !canvas || !SelectObject(screen, canvas)) return 1;
    handle red = CreateSolidBrush(RED);

    // A framed EMF: one inch square, a red square drawn inside.
    const rect inch = {0, 0, 2540, 2540};
    handle recorder = CreateEnhMetaFileW(0, 0, &inch, description);
    if (!recorder || GetObjectType(recorder) != 12) return 2;
    SelectObject(recorder, red);
    if (!PatBlt(recorder, 10, 10, 20, 20, PATCOPY)) return 3;
    handle picture = CloseEnhMetaFile(recorder);
    if (!picture || GetObjectType(picture) != 13 || GetObjectType(recorder)) return 4;
    emf_header info;
    if (GetEnhMetaFileHeader(picture, 0, 0) != sizeof(info) || GetEnhMetaFileHeader(picture, sizeof(info), &info) != sizeof(info)) return 5;
    if (info.type != 1 || info.signature != 0x464d4520 || info.records != 3 || info.bounds.left != 10 || info.bounds.top != 10 ||
        info.bounds.right != 29 || info.bounds.bottom != 29 || info.frame.right != 2540 || info.description_count != 8) return 6;
    u16 text[16];
    if (GetEnhMetaFileDescriptionW(picture, 0, 0) != 8 || GetEnhMetaFileDescriptionW(picture, 16, text) != 8 ||
        text[0] != 'A' || text[3] || text[4] != 'P' || text[7]) return 7;
    if (GetEnhMetaFilePaletteEntries(picture, 0, 0)) return 8;

    // Bytes round-trip and play back scaled into half the size.
    const u32 size = GetEnhMetaFileBits(picture, 0, 0);
    if (!size || size > sizeof(storage) || GetEnhMetaFileBits(picture, size, storage) != size) return 9;
    handle again = SetEnhMetaFileBits(size, storage);
    if (!again) return 10;
    PatBlt(screen, 0, 0, 100, 100, WHITENESS);
    const rect half = {0, 0, 48, 48};
    if (!PlayEnhMetaFile(screen, again, &half)) return 11;
    if (GetPixel(screen, 7, 7) != RED || GetPixel(screen, 3, 3) != 0xffffff || GetPixel(screen, 60, 60) != 0xffffff) return 12;
    PatBlt(screen, 0, 0, 100, 100, WHITENESS);
    const rect whole = {0, 0, 96, 96};
    if (!EnumEnhMetaFile(screen, picture, each, 0, &whole) || records != 3 || played != 1) return 13;
    if (GetPixel(screen, 15, 15) != RED || GetPixel(screen, 35, 35) != 0xffffff) return 14;

    // Without a frame the picture is the extent of the drawing.
    recorder = CreateEnhMetaFileW(0, 0, 0, 0);
    SelectObject(recorder, red);
    PatBlt(recorder, 50, 60, 20, 20, PATCOPY);
    handle tight = CloseEnhMetaFile(recorder);
    if (!tight || GetEnhMetaFileHeader(tight, sizeof(info), &info) != sizeof(info) || info.bounds.left != 50 ||
        info.bounds.top != 60 || info.bounds.right != 69 || info.bounds.bottom != 79 || info.frame.left <= 0) return 15;
    if (GetEnhMetaFileDescriptionW(tight, 16, text)) return 16;

    // EMF to WMF and back.
    const u32 wmf_size = GetWinMetaFileBits(picture, 0, 0, 8, 0);
    if (!wmf_size || wmf_size > sizeof(other) || GetWinMetaFileBits(picture, wmf_size, other, 8, 0) != wmf_size) return 17;
    handle converted = SetWinMetaFileBits(wmf_size, other, 0, 0);
    if (!converted) return 18;
    PatBlt(screen, 0, 0, 100, 100, WHITENESS);
    if (!PlayEnhMetaFile(screen, converted, &whole) || GetPixel(screen, 15, 15) != RED) return 19;

    // A Windows metafile replays at its recorded coordinates.
    handle old_style = CreateMetaFileW(0);
    if (!old_style || GetObjectType(old_style) != 4) return 20;
    SelectObject(old_style, red);
    PatBlt(old_style, 5, 5, 10, 10, PATCOPY);
    handle wmf = CloseMetaFile(old_style);
    if (!wmf || GetObjectType(wmf) != 9) return 21;
    const u32 wmf_bytes = GetMetaFileBitsEx(wmf, 0, 0);
    if (!wmf_bytes || wmf_bytes > sizeof(other) || GetMetaFileBitsEx(wmf, wmf_bytes, other) != wmf_bytes) return 22;
    handle wmf_again = SetMetaFileBitsEx(wmf_bytes, other), wmf_copy = CopyMetaFileW(wmf, 0);
    if (!wmf_again || !wmf_copy) return 23;
    PatBlt(screen, 0, 0, 100, 100, WHITENESS);
    if (!PlayMetaFile(screen, wmf_again) || GetPixel(screen, 10, 10) != RED || GetPixel(screen, 20, 20) != 0xffffff) return 24;

    // Guest-named files are not used; malformed bytes are refused.
    if (CreateEnhMetaFileW(0, file_name, 0, 0) || GetEnhMetaFileW(file_name) || CopyEnhMetaFileW(picture, file_name)) return 25;
    if (SetEnhMetaFileBits(8, storage + 4) || SetMetaFileBitsEx(4, other)) return 26;
    handle copy = CopyEnhMetaFileW(picture, 0);
    if (!copy || GetEnhMetaFileBits(copy, 0, 0) != size) return 27;

    if (!DeleteEnhMetaFile(picture) || !DeleteEnhMetaFile(again) || !DeleteEnhMetaFile(tight) || !DeleteEnhMetaFile(converted) ||
        !DeleteEnhMetaFile(copy) || DeleteEnhMetaFile(picture)) return 28;
    if (!DeleteMetaFile(wmf) || !DeleteMetaFile(wmf_again) || !DeleteMetaFile(wmf_copy) || DeleteMetaFile(wmf)) return 29;
    DeleteObject(red);
    if (!DeleteDC(screen) || !DeleteObject(canvas)) return 30;
    return PRINT("GUI metafiles OK\n") ? 0 : 31;
}
