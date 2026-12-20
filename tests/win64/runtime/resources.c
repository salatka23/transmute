#include "api.h"

IMPORT handle FindResourceW(handle, const u16*, const u16*);
IMPORT handle FindResourceA(handle, const char*, const char*);
IMPORT handle FindResourceExW(handle, const u16*, const u16*, u16);
IMPORT handle FindResourceExA(handle, const char*, const char*, u16);
IMPORT handle LoadResource(handle, handle);
IMPORT const void* LockResource(handle);
IMPORT u32 SizeofResource(handle, handle);
IMPORT int FreeResource(handle);
IMPORT int LoadStringW(handle, u32, u16*, int);
IMPORT int LoadStringA(handle, u32, char*, int);

#define ID(n) ((const u16*)(u64)(n))
static const u16 expected[] = {'H','i',0,0x03a9,0xd83d,0xde80};
static u16 output[64];
static char bytes[128];

static int raw(handle module, handle info, const char* text, u32 length) {
    if (!info || SizeofResource(module, info) != length) return 0;
    handle data = LoadResource(module, info);
    const char* p = LockResource(data);
    if (!data || !p || (u64)p < (u64)GetModuleHandleW(0)) return 0;
    for (u32 i = 0; i < length; ++i) if (p[i] != text[i]) return 0;
    // FreeResource has no effect on the lifetime of a mapped PE resource.
    return !FreeResource(data) && LockResource(data) == p;
}

u32 entry(u64 malformed) {
    handle self = GetModuleHandleW(0);
    if (malformed) {
        output[0] = 0x7777;
        if (malformed == 1 && FindResourceW(0, ID(42), ID(10))) return 41;
        if (malformed == 2 && LoadStringW(0, 33, output, 64)) return 42;
        if (malformed == 3 && FindResourceW(0, W("DATA Ω"), W("CUSTOM"))) return 43;
        if (GetLastError() != 1812 || output[0] != 0x7777) return 44;
        return PRINT("malformed resource rejected\n") ? 0 : 45;
    }
    handle english = FindResourceW(0, ID(42), ID(10));
    if (!raw(self, english, "english", 7)) return 1;
    if (FindResourceA(self, "#42", "#10") != english) return 2;
    if (FindResourceExW(0, W("#10"), W("#42"), 0x409) != english) return 3;
    handle french = FindResourceExA(self, "#10", "#42", 0x40c);
    if (french == english || !raw(0, french, "francais", 8)) return 4;
    handle named = FindResourceW(0, W("DATA Ω"), W("CUSTOM"));
    if (!raw(0, named, "named\0data", 10)) return 5;
    if (FindResourceExA(self, "custom", "data Ω", 0x409) != named) return 6;
    if (!raw(0, FindResourceExW(0, ID(10), ID(43), 0x040c), "neutral", 7)) return 7;
    if (FindResourceW(0, ID(42), ID(99)) || GetLastError() != 1813) return 8;
    if (FindResourceW(0, ID(99), ID(10)) || GetLastError() != 1814) return 9;
    if (FindResourceExW(0, ID(10), ID(42), 0x0411) || GetLastError() != 1815) return 10;
    if (FindResourceW((handle)0x77770000, ID(42), ID(10)) || GetLastError() != 126) return 11;
    if (LoadResource(0, (handle)((u64)english + 1)) || GetLastError() != 6) return 12;
    if (SizeofResource(0, (handle)1) || LockResource(english) || LockResource((handle)self)) return 13;
    if (FindResourceW(0, W("#65578"), ID(10)) || GetLastError() != 87) return 14;
    if (FindResourceW(0, (const u16*)0x0000ffffdeadbeefull, ID(10)) || GetLastError() != 998) return 15;

    const u16* mapped = 0;
    if (LoadStringW(0, 33, (u16*)&mapped, 0) != 6 || (u64)mapped < (u64)self) return 16;
    if (LoadStringW(self, 33, output, 64) != 6 || output[6] || mapped[6] != 4) return 17;
    for (u32 i = 0; i < sizeof(expected)/2; ++i)
        if (mapped[i] != expected[i] || output[i] != expected[i]) return 18;
    output[2] = 0x7777;
    if (LoadStringW(0, 33, output, 2) != 1 || output[0] != 'H' || output[1] || output[2] != 0x7777)
        return 19;
    if (LoadStringW(0, 47, output, 64) != 4 || output[0] != 'l' || output[3] != 't') return 20;
    if (LoadStringW(0, 48, output, 64) != 5 || output[0] != 'b' || output[4] != '2') return 21;
    if (LoadStringW(0, 44, output, 64) || LoadStringW(0, 950, output, 64)) return 22;
    if (LoadStringA(self, 34, bytes, 128) != 4 || bytes[0] != 'n' || bytes[3] != 't' || bytes[4]) return 23;
    if (LoadStringW(0, 33, (u16*)mapped, 64) || GetLastError() != 998 || mapped[0] != 'H') return 24;
    handle dll = LoadLibraryW(W("words.dll"));
    if (!dll || dll == self) return 26;
    handle descriptor = FindResourceW(dll, ID(42), ID(10));
    if (!descriptor || descriptor == english || SizeofResource(0, descriptor) || LoadResource(dll, english))
        return 27;
    handle data = LoadResource(dll, descriptor);
    const char* text = LockResource(data);
    if (!text || SizeofResource(dll, descriptor) != 3 || text[0] != 'd' || text[2] != 'l') return 28;
    if (LoadStringW(dll, 33, output, 64) != 3 || output[0] != 'D' || output[2] != 'L') return 29;
    if (!FreeLibrary(dll) || LockResource(data) || SizeofResource(dll, descriptor) ||
        FindResourceW(dll, ID(42), ID(10))) return 30;
    if (FindResourceW(0, ID(42), ID(10)) != english || !raw(0, english, "english", 7)) return 31;
    return PRINT("resources type/name/language, UTF-16 and pointer OK\n") ? 0 : 25;
}
